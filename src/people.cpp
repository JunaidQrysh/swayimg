// SPDX-License-Identifier: MIT
// People: faces found in the library photos grouped by person.

#include "people.hpp"

#include "application.hpp"
#include "buildconf.hpp"
#include "formatfactory.hpp"
#include "imagelist.hpp"
#include "log.hpp"

#ifdef HAVE_FACES
#include "faceengine.hpp"
#endif

#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <queue>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace {

// Size of the face embedding
constexpr size_t EMB = 512;

// Average similarity of two groups of faces to treat them as one person
// (average linkage): tuned for ArcFace w600k_r50 embeddings
constexpr float MERGE_THRESHOLD = 0.45F;
// Similarity of a low quality face to the person to join it
constexpr float WEAK_THRESHOLD = 0.50F;
// Min difference of similarity to the best and second best persons
constexpr float WEAK_MARGIN = 0.05F;
// Number of nearest faces used as merge candidates
constexpr size_t NEIGHBORS = 20;
// Min similarity of the merge candidates
constexpr float NEIGHBOR_MIN = 0.25F;
// Similarity of two faces on one photo to treat them as copies of the same
// person (collages, screenshots of galleries and chats, edited side by side
// versions): different people on one photo almost never reach it
constexpr float COPY_THRESHOLD = 0.60F;
// Slot of the weak face on the photo: no copies can be matched to it
constexpr uint32_t WEAK_SLOT = std::numeric_limits<uint32_t>::max();
// Min number of faces to show an unnamed person
constexpr size_t MIN_FACES = 3;
// Size of the cover thumbnails
constexpr size_t COVER_SIZE = 320;
// Interval of saving the scan results
constexpr auto CHECKPOINT = std::chrono::minutes(2);

// Index file signature
constexpr char INDEX_MAGIC[8] = { 'S', 'W', 'F', 'A', 'C', 'E', '0', '1' };

/**
 * Check if face is good enough to form persons: embedding norm of ArcFace
 * models drops for blurry, small, covered or turned away faces.
 */
bool is_eligible(const float score, const float norm)
{
    return norm >= 20.0F || (norm >= 18.0F && score >= 0.8F);
}

/** Check if low quality face can still join a person. */
bool is_usable(const float norm)
{
    return norm >= 15.0F;
}

/**
 * Face quality for the cover choice: clear faces looking at the camera.
 * Head pose is estimated from the landmarks: turned head moves the nose
 * aside from the eyes center, tilted up/down head moves it to the eyes or
 * mouth. Low quality faces are used only if there are no better ones.
 */
float cover_quality(const float score, const float norm,
                    const std::array<float, 10>& lm)
{
    if (!is_usable(norm)) {
        return -1000.0F;
    }
    const float eye_x = (lm[0] + lm[2]) / 2;
    const float eye_y = (lm[1] + lm[3]) / 2;
    const float eyes = std::hypot(lm[2] - lm[0], lm[3] - lm[1]);
    if (score < 0.8F || norm < 20.0F || eyes <= 0) {
        return norm - 100.0F;
    }
    // nose and mouth relative to the eyes center in leveled face
    const float c = (lm[2] - lm[0]) / eyes;
    const float s = (lm[3] - lm[1]) / eyes;
    const auto level = [&](const float x, const float y) {
        const float dx = x - eye_x;
        const float dy = y - eye_y;
        return std::pair { dx * c + dy * s, dy * c - dx * s };
    };
    const auto [nose_x, nose_y] = level(lm[4], lm[5]);
    const auto [mouth_x, mouth_y] =
        level((lm[6] + lm[8]) / 2, (lm[7] + lm[9]) / 2);
    const float yaw = std::abs(nose_x) / eyes;
    const float pitch = mouth_y > 0 ? nose_y / mouth_y : 0;
    return 10.0F - yaw * 6.0F - std::abs(pitch - 0.5F) * 4.0F +
        std::min(eyes, 60.0F) / 60.0F;
}

/** Get XDG directory. */
std::filesystem::path xdg_dir(const char* env, const char* fallback)
{
    const char* xdg = std::getenv(env);
    if (xdg && *xdg) {
        return xdg;
    }
    const char* home = std::getenv("HOME");
    if (!home) {
        return {};
    }
    return std::filesystem::path(home) / fallback;
}

/** Get directory of saved faces and persons. */
std::filesystem::path data_dir()
{
    const std::filesystem::path dir = xdg_dir("XDG_DATA_HOME", ".local/share");
    return dir.empty() ? dir : dir / "swayimg" / "faces";
}

/** Get directory of cover thumbnails. */
std::filesystem::path covers_dir()
{
    const std::filesystem::path dir = xdg_dir("XDG_CACHE_HOME", ".cache");
    return dir.empty() ? dir : dir / "swayimg" / "faces";
}

/** Get file stamp (size and mtime) to detect changes. */
[[maybe_unused]] std::pair<uint64_t, int64_t>
file_stamp(const std::filesystem::path& path)
{
    std::error_code ec;
    const uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec) {
        return { 0, 0 };
    }
    const auto mtime = std::filesystem::last_write_time(path, ec);
    if (ec) {
        return { 0, 0 };
    }
    return { size, static_cast<int64_t>(mtime.time_since_epoch().count()) };
}

/**
 * Get hash of the file content.
 * @param path file path
 * @return hash, 0 on errors
 */
[[maybe_unused]] uint64_t content_hash(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return 0;
    }
    // 64-bit multiply-mix over 8 byte words
    constexpr uint64_t prime = 0x9e3779b97f4a7c15ULL;
    uint64_t hash = 0xcbf29ce484222325ULL;
    std::vector<char> buf(1 << 20);
    while (file) {
        file.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto len = static_cast<size_t>(file.gcount());
        size_t i = 0;
        for (; i + 8 <= len; i += 8) {
            uint64_t word;
            std::memcpy(&word, &buf[i], sizeof(word));
            hash = (hash ^ word) * prime;
            hash ^= hash >> 29;
        }
        for (; i < len; ++i) {
            hash = (hash ^ static_cast<uint8_t>(buf[i])) * prime;
        }
    }
    if (file.bad()) {
        return 0;
    }
    return hash ? hash : 1;
}

/** Convert float to half precision. */
[[maybe_unused]] uint16_t to_half(const float value)
{
    const auto bits = std::bit_cast<uint32_t>(value);
    const uint32_t sign = (bits >> 16) & 0x8000;
    const int32_t exp = static_cast<int32_t>((bits >> 23) & 0xff) - 127 + 15;
    uint32_t mant = bits & 0x7fffff;
    if (exp <= 0) {
        if (exp < -10) {
            return static_cast<uint16_t>(sign);
        }
        mant |= 0x800000;
        const uint32_t shift = static_cast<uint32_t>(14 - exp);
        uint32_t half = mant >> shift;
        if ((mant >> (shift - 1)) & 1) {
            ++half;
        }
        return static_cast<uint16_t>(sign | half);
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7c00);
    }
    uint32_t half = sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13);
    if (mant & 0x1000) {
        ++half;
    }
    return static_cast<uint16_t>(half);
}

/** Convert half precision to float. */
float from_half(const uint16_t half)
{
    const uint32_t sign = static_cast<uint32_t>(half & 0x8000) << 16;
    const uint32_t exp = (half >> 10) & 0x1f;
    const uint32_t mant = half & 0x3ff;
    if (exp == 0) {
        const float val = std::ldexp(static_cast<float>(mant), -24);
        return sign ? -val : val;
    }
    if (exp == 31) {
        return std::bit_cast<float>(sign | 0x7f800000 | (mant << 13));
    }
    return std::bit_cast<float>(sign | ((exp + 112) << 23) | (mant << 13));
}

/** Face with embedding as stored in the index file. */
struct StoredFace {
    uint32_t id = 0;
    float box[4] = {};
    float landmarks[10] = {};
    float score = 0;
    float norm = 0;
    std::vector<uint16_t> embedding; ///< Half floats, empty if not loaded
};

/** Photo record in the index file. */
struct StoredFile {
    std::filesystem::path path;
    uint64_t size = 0;
    int64_t mtime = 0;
    std::vector<StoredFace> faces;
};

/** Faces index file. */
struct IndexFile {
    uint32_t next_face = 1;
    std::vector<StoredFile> files;

    static std::filesystem::path path() { return data_dir() / "index"; }

    /** Load index, embeddings are skipped if not needed. */
    bool load(const bool embeddings)
    {
        files.clear();
        std::ifstream in(path(), std::ios::binary);
        if (!in.is_open()) {
            return false;
        }
        const auto get = [&in](auto& val) {
            in.read(reinterpret_cast<char*>(&val), sizeof(val));
        };
        char magic[sizeof(INDEX_MAGIC)];
        in.read(magic, sizeof(magic));
        if (!in || std::memcmp(magic, INDEX_MAGIC, sizeof(magic)) != 0) {
            Log::error("Invalid faces index {}", path().string());
            return false;
        }
        uint32_t count = 0;
        get(next_face);
        get(count);
        files.reserve(count);
        for (uint32_t i = 0; in && i < count; ++i) {
            StoredFile file;
            uint16_t len = 0;
            get(len);
            std::string name(len, 0);
            in.read(name.data(), len);
            file.path = name;
            get(file.size);
            get(file.mtime);
            uint16_t nfaces = 0;
            get(nfaces);
            file.faces.resize(nfaces);
            for (StoredFace& face : file.faces) {
                get(face.id);
                get(face.box);
                get(face.landmarks);
                get(face.score);
                get(face.norm);
                if (embeddings) {
                    face.embedding.resize(EMB);
                    in.read(reinterpret_cast<char*>(face.embedding.data()),
                            EMB * sizeof(uint16_t));
                } else {
                    in.seekg(EMB * sizeof(uint16_t), std::ios::cur);
                }
            }
            files.push_back(std::move(file));
        }
        if (!in) {
            Log::error("Faces index {} is damaged", path().string());
            files.clear();
            return false;
        }
        return true;
    }

    /** Save index (with embeddings). */
    bool save() const
    {
        const std::filesystem::path file_path = path();
        std::error_code ec;
        std::filesystem::create_directories(file_path.parent_path(), ec);
        std::filesystem::path tmp = file_path;
        tmp += ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                Log::error("Unable to save faces to {}", file_path.string());
                return false;
            }
            const auto put = [&out](const auto& val) {
                out.write(reinterpret_cast<const char*>(&val), sizeof(val));
            };
            out.write(INDEX_MAGIC, sizeof(INDEX_MAGIC));
            put(next_face);
            put(static_cast<uint32_t>(files.size()));
            for (const StoredFile& file : files) {
                const std::string name = file.path.string();
                put(static_cast<uint16_t>(name.size()));
                out.write(name.data(), static_cast<std::streamsize>(name.size()));
                put(file.size);
                put(file.mtime);
                put(static_cast<uint16_t>(file.faces.size()));
                for (const StoredFace& face : file.faces) {
                    put(face.id);
                    put(face.box);
                    put(face.landmarks);
                    put(face.score);
                    put(face.norm);
                    out.write(
                        reinterpret_cast<const char*>(face.embedding.data()),
                        EMB * sizeof(uint16_t));
                }
            }
            if (!out) {
                Log::error("Unable to write faces to {}", file_path.string());
                return false;
            }
        }
        std::filesystem::rename(tmp, file_path, ec);
        if (ec) {
            Log::error("Unable to save faces to {}: {}", file_path.string(),
                       ec.message());
            return false;
        }
        return true;
    }

    /** Get faces index without embeddings. */
    [[nodiscard]] People::Index lite() const
    {
        People::Index index;
        for (const StoredFile& file : files) {
            if (file.faces.empty()) {
                continue;
            }
            const auto fidx = static_cast<uint32_t>(index.files.size());
            index.files.push_back(file.path);
            for (const StoredFace& face : file.faces) {
                People::Face& lf = index.faces[face.id];
                lf.file = fidx;
                std::memcpy(lf.box, face.box, sizeof(lf.box));
                std::ranges::copy(face.landmarks, lf.landmarks.begin());
                lf.quality =
                    cover_quality(face.score, face.norm, lf.landmarks);
            }
        }
        return index;
    }
};

/** Set low priority for the current thread: keep UI responsive. */
void low_priority()
{
    setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);
}

/**
 * Compute dot product of two embeddings.
 * @param a,b embeddings
 * @return dot product
 */
#if defined(__x86_64__) && defined(__GNUC__)
__attribute__((target_clones("avx512f", "avx2", "default")))
#endif
float dot(const float* a, const float* b)
{
    float acc[16] = {};
    for (size_t i = 0; i < EMB; i += 16) {
        for (size_t j = 0; j < 16; ++j) {
            acc[j] += a[i + j] * b[i + j];
        }
    }
    float sum = 0;
    for (const float v : acc) {
        sum += v;
    }
    return sum;
}

/**
 * Compute dot products of embedding blocks.
 * @param rows,nrows first block
 * @param cols,ncols second block
 * @param out output matrix nrows x ncols
 */
#if defined(__x86_64__) && defined(__GNUC__)
__attribute__((target_clones("avx512f", "avx2", "default")))
#endif
void dot_block(const float* rows, const size_t nrows, const float* cols,
               const size_t ncols, float* out)
{
    for (size_t r = 0; r < nrows; ++r) {
        const float* a = rows + r * EMB;
        for (size_t c = 0; c < ncols; ++c) {
            const float* b = cols + c * EMB;
            float acc[16] = {};
            for (size_t i = 0; i < EMB; i += 16) {
                for (size_t j = 0; j < 16; ++j) {
                    acc[j] += a[i + j] * b[i + j];
                }
            }
            float sum = 0;
            for (const float v : acc) {
                sum += v;
            }
            out[r * ncols + c] = sum;
        }
    }
}

/**
 * Find nearest neighbors of each embedding (brute force).
 * @param emb embeddings, n x EMB
 * @param n number of embeddings
 * @return neighbors of each embedding: index and similarity
 */
std::vector<std::vector<std::pair<uint32_t, float>>>
nearest(const std::vector<float>& emb, const size_t n)
{
    constexpr size_t ROWS = 32;
    constexpr size_t COLS = 256;
    std::vector<std::vector<std::pair<uint32_t, float>>> result(n);
    std::atomic<size_t> next_row = 0;

    const auto worker = [&] {
        std::vector<float> dots(ROWS * COLS);
        using Item = std::pair<float, uint32_t>; // min heap by similarity
        std::vector<std::priority_queue<Item, std::vector<Item>,
                                        std::greater<>>>
            heaps(ROWS);
        while (true) {
            const size_t r0 = next_row.fetch_add(ROWS);
            if (r0 >= n) {
                break;
            }
            const size_t nr = std::min(ROWS, n - r0);
            for (size_t c0 = 0; c0 < n; c0 += COLS) {
                const size_t nc = std::min(COLS, n - c0);
                dot_block(&emb[r0 * EMB], nr, &emb[c0 * EMB], nc,
                          dots.data());
                for (size_t r = 0; r < nr; ++r) {
                    auto& heap = heaps[r];
                    for (size_t c = 0; c < nc; ++c) {
                        const float sim = dots[r * nc + c];
                        const size_t idx = c0 + c;
                        if (idx == r0 + r || sim < NEIGHBOR_MIN) {
                            continue;
                        }
                        if (heap.size() < NEIGHBORS) {
                            heap.emplace(sim, static_cast<uint32_t>(idx));
                        } else if (sim > heap.top().first) {
                            heap.pop();
                            heap.emplace(sim, static_cast<uint32_t>(idx));
                        }
                    }
                }
            }
            for (size_t r = 0; r < nr; ++r) {
                auto& heap = heaps[r];
                auto& out = result[r0 + r];
                while (!heap.empty()) {
                    out.emplace_back(heap.top().second, heap.top().first);
                    heap.pop();
                }
            }
        }
    };

    const size_t threads =
        std::max<size_t>(1, std::thread::hardware_concurrency());
    std::vector<std::thread> pool;
    for (size_t i = 0; i < threads; ++i) {
        pool.emplace_back(worker);
    }
    for (auto& it : pool) {
        it.join();
    }
    return result;
}

/** Group of faces during clustering. */
struct Cluster {
    std::vector<float> sum;          ///< Sum of embeddings
    size_t count = 0;                ///< Number of embeddings in sum
    uint32_t person = 0;             ///< Person (pinned) or 0
    std::vector<uint32_t> members;   ///< Faces (indices)
    /** Photos of the faces: photo -> slot (copies of one face share it). */
    std::unordered_map<uint32_t, uint32_t> photos;
    std::unordered_set<uint32_t> rejected; ///< Persons the faces can't join
    std::unordered_set<uint32_t> links;    ///< Neighbor clusters
    uint32_t version = 0;            ///< Changes counter
    bool alive = true;               ///< Not merged into another cluster
};

/** Average similarity of two clusters (average linkage). */
float similarity(const Cluster& a, const Cluster& b)
{
    if (!a.count || !b.count) {
        return -1;
    }
    return dot(a.sum.data(), b.sum.data()) /
        (static_cast<float>(a.count) * static_cast<float>(b.count));
}

/** Check if clusters can be merged. */
bool can_merge(const Cluster& a, const Cluster& b)
{
    if (a.person && b.person) {
        return false; // persons are merged only by the user
    }
    if ((a.person && b.rejected.contains(a.person)) ||
        (b.person && a.rejected.contains(b.person))) {
        return false;
    }
    // the same person can't be twice on one photo, except for copies
    const Cluster& small = a.photos.size() < b.photos.size() ? a : b;
    const Cluster& large = &small == &a ? b : a;
    return std::ranges::none_of(small.photos, [&large](const auto& it) {
        const auto lit = large.photos.find(it.first);
        return lit != large.photos.end() && lit->second != it.second;
    });
}

/**
 * Group faces into persons.
 * @param index faces index with embeddings
 * @param snap current persons
 * @return new persons and assignments
 */
People::Snapshot group_faces(const IndexFile& index, const People::Snapshot& snap)
{
    const Log::PerfTimer timer;

    // flat list of faces
    struct Item {
        uint32_t id;
        uint32_t photo;
        float score;
        float norm;
        const std::vector<uint16_t>* emb;
        const float* landmarks;
    };
    std::vector<Item> items;
    for (size_t f = 0; f < index.files.size(); ++f) {
        for (const StoredFace& face : index.files[f].faces) {
            items.push_back({ face.id, static_cast<uint32_t>(f), face.score,
                              face.norm, &face.embedding, face.landmarks });
        }
    }

    // persons confirmed by the user are kept, other ones are rebuilt
    const auto person_of = [&snap](const uint32_t face) -> uint32_t {
        const auto it = snap.assign.find(face);
        if (it == snap.assign.end()) {
            return 0;
        }
        const auto pit = snap.persons.find(it->second);
        return pit != snap.persons.end() && pit->second.pinned ? it->second
                                                                : 0;
    };
    std::unordered_map<uint32_t, std::unordered_set<uint32_t>> rejects;
    for (const auto& [face, person] : snap.rejects) {
        rejects[face].insert(person);
    }

    // eligible faces form clusters
    std::vector<uint32_t> elig;
    for (size_t i = 0; i < items.size(); ++i) {
        if (is_eligible(items[i].score, items[i].norm)) {
            elig.push_back(static_cast<uint32_t>(i));
        }
    }
    std::vector<float> emb(elig.size() * EMB);
    for (size_t e = 0; e < elig.size(); ++e) {
        const auto& src = *items[elig[e]].emb;
        for (size_t i = 0; i < EMB; ++i) {
            emb[e * EMB + i] = from_half(src[i]);
        }
    }
    const auto neighbors = nearest(emb, elig.size());

    // slots of faces on their photos: copies of the same face share the slot
    // of the most similar previous face (faces of one photo are adjacent)
    std::vector<uint32_t> slot(elig.size());
    for (size_t e = 0; e < elig.size(); ++e) {
        slot[e] = static_cast<uint32_t>(e);
        float best = COPY_THRESHOLD;
        for (size_t o = e; o-- > 0 &&
             items[elig[o]].photo == items[elig[e]].photo;) {
            const float sim = dot(&emb[e * EMB], &emb[o * EMB]);
            if (sim >= best) {
                best = sim;
                slot[e] = slot[o];
            }
        }
    }

    // initial clusters: pinned persons and single faces
    std::vector<Cluster> clusters;
    std::unordered_map<uint32_t, uint32_t> person_cluster;
    std::vector<uint32_t> cluster_of(elig.size());
    for (size_t e = 0; e < elig.size(); ++e) {
        const Item& item = items[elig[e]];
        const uint32_t person = person_of(item.id);
        uint32_t cid;
        if (person) {
            const auto it = person_cluster.find(person);
            if (it != person_cluster.end()) {
                cid = it->second;
            } else {
                cid = static_cast<uint32_t>(clusters.size());
                person_cluster.emplace(person, cid);
                clusters.emplace_back();
                clusters.back().person = person;
                clusters.back().sum.assign(EMB, 0.0F);
            }
        } else {
            cid = static_cast<uint32_t>(clusters.size());
            clusters.emplace_back();
            clusters.back().sum.assign(EMB, 0.0F);
        }
        Cluster& cl = clusters[cid];
        for (size_t i = 0; i < EMB; ++i) {
            cl.sum[i] += emb[e * EMB + i];
        }
        ++cl.count;
        cl.members.push_back(elig[e]);
        cl.photos.emplace(item.photo, slot[e]);
        const auto rit = rejects.find(item.id);
        if (rit != rejects.end()) {
            cl.rejected.insert(rit->second.begin(), rit->second.end());
        }
        cluster_of[e] = cid;
    }

    // merge candidates from the nearest neighbors
    struct Candidate {
        float sim;
        uint32_t a, b;
        uint32_t va, vb;
        bool operator<(const Candidate& other) const
        {
            return sim < other.sim;
        }
    };
    std::priority_queue<Candidate> queue;
    for (size_t e = 0; e < elig.size(); ++e) {
        const uint32_t a = cluster_of[e];
        for (const auto& [n, sim] : neighbors[e]) {
            const uint32_t b = cluster_of[n];
            if (a != b) {
                clusters[a].links.insert(b);
                clusters[b].links.insert(a);
            }
        }
    }
    for (uint32_t a = 0; a < clusters.size(); ++a) {
        for (const uint32_t b : clusters[a].links) {
            if (a < b) {
                queue.push({ similarity(clusters[a], clusters[b]), a, b, 0, 0 });
            }
        }
    }

    // average linkage agglomerative clustering
    while (!queue.empty()) {
        const Candidate cand = queue.top();
        queue.pop();
        if (cand.sim < MERGE_THRESHOLD) {
            break;
        }
        Cluster* ca = &clusters[cand.a];
        Cluster* cb = &clusters[cand.b];
        if (!ca->alive || !cb->alive || ca->version != cand.va ||
            cb->version != cand.vb || !can_merge(*ca, *cb)) {
            continue;
        }
        uint32_t keep = cand.a;
        uint32_t gone = cand.b;
        if (ca->members.size() < cb->members.size()) {
            std::swap(ca, cb);
            std::swap(keep, gone);
        }
        // merge cb into ca
        for (size_t i = 0; i < EMB; ++i) {
            ca->sum[i] += cb->sum[i];
        }
        ca->count += cb->count;
        ca->members.insert(ca->members.end(), cb->members.begin(),
                           cb->members.end());
        ca->photos.insert(cb->photos.begin(), cb->photos.end());
        ca->rejected.insert(cb->rejected.begin(), cb->rejected.end());
        if (!ca->person) {
            ca->person = cb->person;
        }
        for (const uint32_t link : cb->links) {
            if (link != keep) {
                ca->links.insert(link);
            }
        }
        ca->links.erase(gone);
        ++ca->version;
        cb->alive = false;
        cb->members.clear();
        cb->photos.clear();
        cb->links.clear();

        for (const uint32_t link : ca->links) {
            Cluster& other = clusters[link];
            if (!other.alive) {
                continue;
            }
            other.links.erase(gone);
            other.links.insert(keep);
            const uint32_t x = std::min(keep, link);
            const uint32_t y = std::max(keep, link);
            queue.push({ similarity(*ca, other), x, y, clusters[x].version,
                         clusters[y].version });
        }
    }

    // reuse ids of the previous unnamed persons for the same groups
    std::unordered_map<uint32_t, size_t> old_sizes;
    for (const auto& [face, person] : snap.assign) {
        ++old_sizes[person];
    }
    std::unordered_set<uint32_t> reused;
    uint32_t next_person = snap.next_person;

    People::Snapshot result;
    result.generation = snap.generation;
    result.rejects = snap.rejects;
    for (const auto& [id, person] : snap.persons) {
        if (person.pinned) {
            result.persons.emplace(id, person);
        }
    }

    // persons from clusters
    std::vector<uint32_t> people_clusters;
    for (uint32_t cid = 0; cid < clusters.size(); ++cid) {
        Cluster& cl = clusters[cid];
        if (!cl.alive) {
            continue;
        }
        if (!cl.person) {
            if (cl.members.size() < MIN_FACES) {
                continue;
            }
            std::unordered_map<uint32_t, size_t> votes;
            for (const uint32_t m : cl.members) {
                const auto it = snap.assign.find(items[m].id);
                if (it != snap.assign.end()) {
                    ++votes[it->second];
                }
            }
            uint32_t best = 0;
            size_t best_votes = 0;
            for (const auto& [person, count] : votes) {
                if (count > best_votes) {
                    best = person;
                    best_votes = count;
                }
            }
            if (best && !result.persons.contains(best) &&
                !reused.contains(best) && best_votes * 2 > cl.members.size() &&
                best_votes * 2 > old_sizes[best]) {
                cl.person = best;
                reused.insert(best);
            } else {
                cl.person = next_person++;
            }
            People::Person person;
            person.id = cl.person;
            result.persons.emplace(person.id, person);
        }
        for (const uint32_t m : cl.members) {
            result.assign[items[m].id] = cl.person;
        }
        people_clusters.push_back(cid);
    }

    // faces of pinned persons not used for clustering stay with the person
    for (const Item& item : items) {
        if (!result.assign.contains(item.id)) {
            const uint32_t person = person_of(item.id);
            if (person) {
                result.assign[item.id] = person;
            }
        }
    }

    // low quality faces join the most similar person if it's clear enough
    size_t weak_joined = 0;
    for (const Item& item : items) {
        if (result.assign.contains(item.id) ||
            is_eligible(item.score, item.norm) || !is_usable(item.norm)) {
            continue;
        }
        std::vector<float> vec(EMB);
        for (size_t i = 0; i < EMB; ++i) {
            vec[i] = from_half((*item.emb)[i]);
        }
        float best = -1;
        float second = -1;
        uint32_t best_cid = 0;
        for (const uint32_t cid : people_clusters) {
            const Cluster& cl = clusters[cid];
            if (!cl.count) {
                continue;
            }
            const float sim =
                dot(cl.sum.data(), vec.data()) / static_cast<float>(cl.count);
            if (sim > best) {
                second = best;
                best = sim;
                best_cid = cid;
            } else if (sim > second) {
                second = sim;
            }
        }
        if (best < WEAK_THRESHOLD || best - second < WEAK_MARGIN) {
            continue;
        }
        Cluster& cl = clusters[best_cid];
        const auto rit = rejects.find(item.id);
        if (rit != rejects.end() && rit->second.contains(cl.person)) {
            continue;
        }
        // the person is already on the photo: join only as a copy
        const auto pit = cl.photos.find(item.photo);
        if (pit != cl.photos.end()) {
            if (pit->second == WEAK_SLOT ||
                dot(&emb[pit->second * EMB], vec.data()) < COPY_THRESHOLD) {
                continue;
            }
        } else {
            cl.photos.emplace(item.photo, WEAK_SLOT);
        }
        result.assign[item.id] = cl.person;
        ++weak_joined;
    }

    // covers: good quality faces with the most typical look of the person
    // (closest to the average face: no sunglasses, grimaces, etc)
    std::vector<uint32_t> elig_pos(items.size(), 0);
    for (size_t e = 0; e < elig.size(); ++e) {
        elig_pos[elig[e]] = static_cast<uint32_t>(e);
    }
    for (const uint32_t cid : people_clusters) {
        const Cluster& cl = clusters[cid];
        const float len = std::sqrt(dot(cl.sum.data(), cl.sum.data()));
        if (len <= 0) {
            continue;
        }
        uint32_t best = 0;
        float best_quality = -std::numeric_limits<float>::max();
        for (const uint32_t m : cl.members) {
            const Item& item = items[m];
            std::array<float, 10> lm;
            std::copy_n(item.landmarks, lm.size(), lm.begin());
            const float typical =
                dot(&emb[elig_pos[m] * EMB], cl.sum.data()) / len;
            const float quality =
                cover_quality(item.score, item.norm, lm) + typical * 4.0F;
            if (quality > best_quality) {
                best_quality = quality;
                best = item.id;
            }
        }
        if (best) {
            result.persons[cl.person].cover = best;
        }
    }

    result.next_person = next_person;
    Log::verbose("Grouped {} faces ({} eligible, {} weak joined) into {} "
                 "persons in {:.3f} sec",
                 items.size(), elig.size(), weak_joined, result.persons.size(),
                 timer.time());
    return result;
}

} // namespace

People& People::self()
{
    static People singleton;
    return singleton;
}

bool People::supported()
{
#ifdef HAVE_FACES
    return true;
#else
    return false;
#endif
}

void People::load()
{
    if (!loaded) {
        apply_saved(read_saved());
    }
}

void People::preload()
{
    if (loaded || preloading) {
        return;
    }
    preloading = true;
    std::thread([] {
        low_priority();
        Application::self().add_event(
            AppEvent::Callback { [data = read_saved()]() mutable {
                People& people = People::self();
                people.preloading = false;
                if (!people.loaded) { // not loaded synchronously meanwhile
                    people.apply_saved(std::move(data));
                }
            } });
    }).detach();
}

People::Saved People::read_saved()
{
    Saved data;
    IndexFile index;
    if (index.load(false)) {
        Index lite = index.lite();
        data.files = std::move(lite.files);
        data.faces = std::move(lite.faces);
    }
    read_people(data);
    return data;
}

void People::apply_saved(Saved data)
{
    loaded = true;
    files = std::move(data.files);
    faces = std::move(data.faces);
    persons = std::move(data.persons);
    rejects = std::move(data.rejects);
    next_person = data.next_person;
    update_persons();
}

void People::read_people(Saved& data)
{
    std::ifstream file(data_dir() / "people");
    std::string line;
    while (std::getline(file, line)) {
        if (line.size() < 3 || line[0] == '#' || line[1] != ' ') {
            continue;
        }
        std::istringstream ss(line.substr(2));
        switch (line[0]) {
            case 'N': // next person id
                ss >> data.next_person;
                break;
            case 'P': { // person: id, flags, name
                Person person;
                std::string flags;
                ss >> person.id >> flags;
                person.pinned = flags.find('p') != std::string::npos;
                person.hidden = flags.find('h') != std::string::npos;
                std::getline(ss, person.name);
                if (!person.name.empty() && person.name[0] == ' ') {
                    person.name.erase(0, 1);
                }
                if (person.id) {
                    data.next_person = std::max(data.next_person, person.id + 1);
                    data.persons.insert_or_assign(person.id, person);
                }
                break;
            }
            case 'F': { // face assignment: face, person
                uint32_t face = 0, person = 0;
                ss >> face >> person;
                const auto it = data.faces.find(face);
                if (it != data.faces.end() && data.persons.contains(person)) {
                    it->second.person = person;
                }
                break;
            }
            case 'R': { // face rejected by person
                uint32_t face = 0, person = 0;
                ss >> face >> person;
                if (data.faces.contains(face)) {
                    data.rejects.emplace_back(face, person);
                }
                break;
            }
            case 'C': { // cover: person, face
                uint32_t person = 0, face = 0;
                ss >> person >> face;
                const auto it = data.persons.find(person);
                if (it != data.persons.end()) {
                    it->second.cover = face;
                }
                break;
            }
            default:
                break;
        }
    }
}

void People::save_people() const
{
    const std::filesystem::path path = data_dir() / "people";
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::filesystem::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream file(tmp, std::ios::trunc);
        if (!file.is_open()) {
            Log::error("Unable to save people to {}", path.string());
            return;
        }
        file << "# swayimg people: N next id, P person (p - edited by user, "
                "h - hidden), F face of person, R face removed from person, "
                "C cover face of person\n";
        file << "N " << next_person << '\n';
        std::map<uint32_t, const Person*> sorted;
        for (const auto& [id, person] : persons) {
            sorted.emplace(id, &person);
        }
        for (const auto& [id, person] : sorted) {
            std::string flags;
            if (person->pinned) {
                flags += 'p';
            }
            if (person->hidden) {
                flags += 'h';
            }
            file << "P " << id << ' ' << (flags.empty() ? "-" : flags);
            if (!person->name.empty()) {
                file << ' ' << person->name;
            }
            file << '\n';
        }
        std::map<uint32_t, uint32_t> assign;
        for (const auto& [id, face] : faces) {
            if (face.person) {
                assign.emplace(id, face.person);
            }
        }
        for (const auto& [face, person] : assign) {
            file << "F " << face << ' ' << person << '\n';
        }
        for (const auto& [face, person] : rejects) {
            file << "R " << face << ' ' << person << '\n';
        }
        for (const auto& [id, person] : sorted) {
            if (person->cover) {
                file << "C " << id << ' ' << person->cover << '\n';
            }
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        Log::error("Unable to save people to {}: {}", path.string(),
                   ec.message());
    }
}

void People::update_persons()
{
    for (auto& [id, person] : persons) {
        person.faces.clear();
        person.photos = 0;
    }
    file_persons.clear();
    for (const auto& [id, face] : faces) {
        if (!face.person) {
            continue;
        }
        const auto it = persons.find(face.person);
        if (it != persons.end()) {
            it->second.faces.push_back(id);
            if (face.file < files.size()) {
                auto& on_file = file_persons[files[face.file]];
                if (std::ranges::find(on_file, face.person) == on_file.end()) {
                    on_file.push_back(face.person);
                }
            }
        }
    }
    for (auto it = persons.begin(); it != persons.end();) {
        Person& person = it->second;
        if (person.faces.empty() && person.name.empty()) {
            it = persons.erase(it); // nothing left
            continue;
        }
        std::ranges::sort(person.faces);
        std::unordered_set<uint32_t> photos;
        uint32_t best = 0;
        float best_quality = -std::numeric_limits<float>::max();
        for (const uint32_t id : person.faces) {
            const Face& face = faces[id];
            photos.insert(face.file);
            if (face.quality > best_quality) {
                best_quality = face.quality;
                best = id;
            }
        }
        person.photos = photos.size();
        // cover chosen by grouping is kept while the face is still there
        if (!std::ranges::binary_search(person.faces, person.cover)) {
            person.cover = best;
        }
        ++it;
    }

    if (on_update) {
        on_update();
    }
}

std::vector<const People::Person*> People::list(const bool hidden) const
{
    std::vector<const Person*> result;
    for (const auto& [id, person] : persons) {
        if (person.hidden == hidden && listed(person)) {
            result.push_back(&person);
        }
    }
    std::ranges::sort(result, [](const Person* a, const Person* b) {
        if (a->name.empty() != b->name.empty()) {
            return !a->name.empty(); // named first
        }
        if (a->photos != b->photos) {
            return a->photos > b->photos;
        }
        return a->id < b->id;
    });
    return result;
}

bool People::listed(const Person& person)
{
    return person.cover &&
        (!person.name.empty() || person.pinned ||
         person.faces.size() >= MIN_FACES);
}

std::vector<const People::Person*>
People::persons_on(const std::filesystem::path& path) const
{
    std::vector<const Person*> result;
    const auto it = file_persons.find(path);
    if (it == file_persons.end()) {
        return result;
    }
    for (const uint32_t id : it->second) {
        const Person* person = find(id);
        if (person && !person->hidden && listed(*person)) {
            result.push_back(person);
        }
    }
    std::ranges::sort(result, [](const Person* a, const Person* b) {
        if (a->photos != b->photos) {
            return a->photos > b->photos;
        }
        return a->id < b->id;
    });
    return result;
}

const People::Person* People::find(const uint32_t id) const
{
    const auto it = persons.find(id);
    return it == persons.end() ? nullptr : &it->second;
}

std::vector<std::filesystem::path> People::photos(const uint32_t id) const
{
    std::vector<std::filesystem::path> result;
    const Person* person = find(id);
    if (!person) {
        return result;
    }
    std::unordered_set<uint32_t> seen;
    for (const uint32_t face_id : person->faces) {
        const auto it = faces.find(face_id);
        if (it != faces.end() && seen.insert(it->second.file).second) {
            result.push_back(files[it->second.file]);
        }
    }
    return result;
}

std::filesystem::path People::cover_photo(const Person& person) const
{
    const auto it = faces.find(person.cover);
    if (it == faces.end() || it->second.file >= files.size()) {
        return {};
    }
    return files[it->second.file];
}

std::filesystem::path People::cover_path(const Person& person)
{
    return covers_dir() / std::format("{}-aligned.png", person.cover);
}

void People::pin(const uint32_t id)
{
    const auto it = persons.find(id);
    if (it != persons.end()) {
        it->second.pinned = true;
    }
}

void People::edited()
{
    ++generation;
    update_persons();
    save_people();
    if (job_state == State::Idle) {
        start_covers(); // otherwise made when the job is finished
    }
}

uint32_t People::rename(const uint32_t id, const std::string& name)
{
    std::string trimmed = name;
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.back()))) {
        trimmed.pop_back();
    }
    while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) {
        trimmed.erase(0, 1);
    }
    const auto it = persons.find(id);
    if (it == persons.end()) {
        return 0;
    }
    if (!trimmed.empty()) {
        for (const auto& [other_id, other] : persons) {
            if (other_id != id && other.name == trimmed) {
                return merge({ other_id, id }); // same name: same person
            }
        }
    }
    it->second.name = trimmed;
    pin(id);
    edited();
    return id;
}

uint32_t People::merge(const std::vector<uint32_t>& ids)
{
    if (ids.empty() || !persons.contains(ids[0])) {
        return 0;
    }
    const uint32_t keep = ids[0];
    Person& target = persons[keep];
    for (size_t i = 1; i < ids.size(); ++i) {
        const auto it = persons.find(ids[i]);
        if (it == persons.end() || ids[i] == keep) {
            continue;
        }
        if (target.name.empty()) {
            target.name = it->second.name;
        }
        target.hidden = target.hidden && it->second.hidden;
        for (const uint32_t face : it->second.faces) {
            faces[face].person = keep;
        }
        // rejections follow the person
        for (auto& [face, person] : rejects) {
            if (person == ids[i]) {
                person = keep;
            }
        }
        persons.erase(it);
    }
    pin(keep);
    edited();
    return keep;
}

void People::remove_photos(const uint32_t id,
                           const std::vector<std::filesystem::path>& paths)
{
    const auto it = persons.find(id);
    if (it == persons.end()) {
        return;
    }
    std::unordered_set<std::string> remove;
    for (const auto& path : paths) {
        remove.insert(path.string());
    }
    for (const uint32_t face_id : it->second.faces) {
        Face& face = faces[face_id];
        if (remove.contains(files[face.file].string())) {
            face.person = 0;
            rejects.emplace_back(face_id, id);
        }
    }
    pin(id);
    edited();
}

void People::set_hidden(const uint32_t id, const bool hide)
{
    const auto it = persons.find(id);
    if (it == persons.end()) {
        return;
    }
    it->second.hidden = hide;
    pin(id);
    edited();
}

void People::stop_scan()
{
    stop_flag = true;
}

bool People::start_scan(std::vector<Root> roots, Filter filter,
                        std::string& error)
{
#ifndef HAVE_FACES
    (void)roots;
    (void)filter;
    error = "Face recognition is not supported by this build";
    return false;
#else
    if (job_state != State::Idle) {
        error = "Scan is already in progress";
        return false;
    }
    if (!FaceEngine::available(error)) {
        return false;
    }
    load();

    job_state = State::Listing;
    stop_flag = false;
    scan_done = 0;
    scan_total = 0;

    std::thread([this, roots = std::move(roots), filter = std::move(filter)] {
        low_priority();
        const Log::PerfTimer timer;

        IndexFile index;
        index.load(true);

        // find photos
        std::vector<std::pair<std::filesystem::file_time_type,
                              std::filesystem::path>>
            found;
        for (const Root& root : roots) {
            const auto check = [&](const std::filesystem::directory_entry& de) {
                std::error_code ec;
                if (de.is_regular_file(ec) && filter(de.path())) {
                    const auto mtime = de.last_write_time(ec);
                    found.emplace_back(ec ? std::filesystem::file_time_type {}
                                          : mtime,
                                       de.path().lexically_normal());
                }
            };
            std::error_code ec;
            const auto opts =
                std::filesystem::directory_options::skip_permission_denied;
            if (root.recursive) {
                std::filesystem::recursive_directory_iterator dit(root.path,
                                                                  opts, ec);
                for (; !ec && dit != std::filesystem::end(dit);
                     dit.increment(ec)) {
                    std::error_code dir_ec;
                    if (dit->is_directory(dir_ec)) {
                        if (ImageList::is_hidden(dit->path())) {
                            dit.disable_recursion_pending();
                        }
                        continue;
                    }
                    check(*dit);
                }
            } else {
                std::filesystem::directory_iterator dit(root.path, opts, ec);
                for (; !ec && dit != std::filesystem::end(dit);
                     dit.increment(ec)) {
                    check(*dit);
                }
            }
        }
        // newest first: recent photos are ready earlier
        std::ranges::sort(found, [](const auto& a, const auto& b) {
            return a.first != b.first ? a.first > b.first : a.second < b.second;
        });
        found.erase(std::unique(found.begin(), found.end(),
                                [](const auto& a, const auto& b) {
                                    return a.second == b.second;
                                }),
                    found.end());

        // keep unchanged files, drop removed ones
        std::unordered_map<std::string, size_t> known;
        for (size_t i = 0; i < index.files.size(); ++i) {
            known.emplace(index.files[i].path.string(), i);
        }
        std::vector<StoredFile> kept;
        std::vector<std::filesystem::path> todo;
        for (const auto& [mtime, path] : found) {
            const auto it = known.find(path.string());
            if (it != known.end()) {
                StoredFile& rec = index.files[it->second];
                const auto [size, stamp] = file_stamp(path);
                if (rec.size == size && rec.mtime == stamp) {
                    kept.push_back(std::move(rec));
                    continue;
                }
            }
            todo.push_back(path);
        }
        const size_t removed = index.files.size() - kept.size();
        index.files = std::move(kept);
        scan_total = todo.size();

        // byte-identical copies reuse faces of the original instead of
        // being processed again: only files of the same size are hashed
        std::unordered_map<uint64_t, std::vector<std::filesystem::path>>
            by_size;
        for (const StoredFile& rec : index.files) {
            by_size[rec.size].push_back(rec.path);
        }
        std::vector<uint64_t> todo_sizes(todo.size());
        for (size_t i = 0; i < todo.size(); ++i) {
            todo_sizes[i] = file_stamp(todo[i]).first;
            by_size[todo_sizes[i]].push_back(todo[i]);
        }
        std::unordered_map<std::string, uint64_t> hashes;
        for (const auto& [size, paths] : by_size) {
            if (paths.size() > 1 && size) {
                for (const auto& path : paths) {
                    hashes.emplace(path.string(), content_hash(path));
                }
            }
        }
        std::unordered_map<uint64_t, std::filesystem::path> originals;
        for (const StoredFile& rec : index.files) {
            const auto it = hashes.find(rec.path.string());
            if (it != hashes.end() && it->second) {
                originals.emplace(it->second ^ rec.size, rec.path);
            }
        }
        std::vector<std::filesystem::path> unique;
        std::unordered_map<std::string, std::vector<std::filesystem::path>>
            copies; // original -> copies
        size_t num_copies = 0;
        for (size_t i = 0; i < todo.size(); ++i) {
            const auto it = hashes.find(todo[i].string());
            if (it != hashes.end() && it->second) {
                const uint64_t key = it->second ^ todo_sizes[i];
                const auto [orig, inserted] = originals.emplace(key, todo[i]);
                if (!inserted) {
                    copies[orig->second.string()].push_back(todo[i]);
                    ++num_copies;
                    continue;
                }
            }
            unique.push_back(todo[i]);
        }
        size_t new_faces = 0;
        size_t reused = 0;
        const auto copy_faces =
            [&](const std::filesystem::path& path, const size_t from) {
            StoredFile rec;
            rec.path = path;
            std::tie(rec.size, rec.mtime) = file_stamp(path);
            rec.faces = index.files[from].faces;
            for (StoredFace& face : rec.faces) {
                face.id = index.next_face++;
            }
            new_faces += rec.faces.size();
            index.files.push_back(std::move(rec));
            ++reused;
            ++scan_done;
        };
        // add copies of the file right after it, so the progress always
        // matches the index contents (also when the scan is stopped)
        const auto add_copies = [&](const size_t from) {
            const auto it = copies.find(index.files[from].path.string());
            if (it != copies.end()) {
                for (const std::filesystem::path& path : it->second) {
                    copy_faces(path, from);
                }
                copies.erase(it);
            }
        };

        job_state = State::Scanning;
        Application::redraw();
        Log::verbose("Faces scan: {} photos found, {} to scan ({} copies), "
                     "{} known",
                     found.size(), todo.size(), num_copies,
                     index.files.size());

        // decode photos in a separate thread while faces are processed
        std::mutex mutex;
        std::condition_variable cond;
        std::deque<std::pair<std::filesystem::path, ImagePtr>> queue;
        bool decoded_all = false;
        std::thread decoder([&] {
            low_priority();
            for (const auto& path : unique) {
                if (stop_flag) {
                    break;
                }
                auto entry = std::make_shared<ImageEntry>();
                entry->path = path;
                ImagePtr image = FormatFactory::self().load(entry, true);
                std::unique_lock lock(mutex);
                cond.wait(lock, [&] {
                    return queue.size() < 2 || stop_flag;
                });
                queue.emplace_back(path, std::move(image));
                cond.notify_all();
            }
            const std::scoped_lock lock(mutex);
            decoded_all = true;
            cond.notify_all();
        });

        FaceEngine engine;
        std::string error;
        bool engine_ok = engine.init(
            std::max<size_t>(1, std::thread::hardware_concurrency()), error);
        if (!engine_ok) {
            Log::error("Unable to load face models: {}", error);
            stop_flag = true;
        } else {
            // copies of known files don't need the detector
            for (size_t i = 0, known_files = index.files.size();
                 i < known_files; ++i) {
                add_copies(i);
            }
        }

        auto last_save = std::chrono::steady_clock::now();
        auto last_redraw = last_save;
        while (true) {
            std::pair<std::filesystem::path, ImagePtr> item;
            {
                std::unique_lock lock(mutex);
                cond.wait(lock, [&] {
                    return !queue.empty() || decoded_all;
                });
                if (queue.empty() || stop_flag) {
                    break;
                }
                item = std::move(queue.front());
                queue.pop_front();
                cond.notify_all();
            }

            StoredFile rec;
            rec.path = item.first;
            std::tie(rec.size, rec.mtime) = file_stamp(item.first);
            if (item.second && !item.second->frames.empty()) {
                for (const FaceEngine::Face& face :
                     engine.process(item.second->frames[0].pm)) {
                    StoredFace sf;
                    sf.id = index.next_face++;
                    std::ranges::copy(face.box, sf.box);
                    std::ranges::copy(face.landmarks, sf.landmarks);
                    sf.score = face.score;
                    sf.norm = face.norm;
                    sf.embedding.resize(EMB);
                    for (size_t i = 0; i < EMB; ++i) {
                        sf.embedding[i] = to_half(face.embedding[i]);
                    }
                    rec.faces.push_back(std::move(sf));
                }
            }
            new_faces += rec.faces.size();
            index.files.push_back(std::move(rec));
            ++scan_done;
            add_copies(index.files.size() - 1);

            const auto now = std::chrono::steady_clock::now();
            if (now - last_save > CHECKPOINT) {
                index.save(); // don't lose much if the app is closed
                last_save = now;
            }
            if (now - last_redraw > std::chrono::milliseconds(500)) {
                Application::redraw();
                last_redraw = now;
            }
        }
        {
            const std::scoped_lock lock(mutex);
            stop_flag = stop_flag || !engine_ok;
            cond.notify_all();
        }
        decoder.join();

        if (engine_ok && (scan_done || removed)) {
            index.save();
        }
        Log::verbose("Faces scan: {} photos ({} copies), {} new faces in "
                     "{:.1f} sec",
                     scan_done.load(), reused, new_faces, timer.time());

        std::string message;
        if (!engine_ok) {
            message = std::format("Face recognition failed: {}", error);
        } else if (todo.empty()) {
            message = "No new photos";
        } else {
            message = std::format("{} new {} on {} photos", new_faces,
                                  new_faces == 1 ? "face" : "faces",
                                  scan_done.load());
        }
        Application::self().add_event(AppEvent::Callback {
            [lite = index.lite(), message]() mutable {
                People::self().apply_index(std::move(lite), message);
            } });
    }).detach();

    return true;
#endif // HAVE_FACES
}

void People::apply_index(Index index, const std::string& message)
{
    // keep assignments of known faces
    for (auto& [id, face] : index.faces) {
        const auto it = faces.find(id);
        if (it != faces.end()) {
            face.person = it->second.person;
        }
    }
    files = std::move(index.files);
    faces = std::move(index.faces);
    std::erase_if(rejects, [this](const auto& it) {
        return !faces.contains(it.first);
    });
    summary = message;
    update_persons();
    start_grouping();
}

void People::start_grouping()
{
    job_state = State::Grouping;
    Application::redraw();

    Snapshot snap;
    snap.generation = generation;
    snap.next_person = next_person;
    snap.persons = persons;
    snap.rejects = rejects;
    for (const auto& [id, face] : faces) {
        if (face.person) {
            snap.assign.emplace(id, face.person);
        }
    }

    std::thread([snap = std::move(snap)] {
        low_priority();
        IndexFile index;
        index.load(true);
        Snapshot result = group_faces(index, snap);
        Application::self().add_event(
            AppEvent::Callback { [result = std::move(result)]() mutable {
                People::self().apply_groups(std::move(result));
            } });
    }).detach();
}

void People::apply_groups(Snapshot result)
{
    if (result.generation != generation) {
        start_grouping(); // persons were edited during grouping
        return;
    }
    persons = std::move(result.persons);
    next_person = std::max(next_person, result.next_person);
    for (auto& [id, face] : faces) {
        const auto it = result.assign.find(id);
        face.person = it == result.assign.end() ? 0 : it->second;
    }
    ++generation;
    update_persons();
    save_people();
    start_covers();
}

void People::start_covers()
{
    // covers to make
    struct Job {
        uint32_t face;
        std::filesystem::path photo;
        std::array<float, 10> landmarks;
    };
    std::vector<Job> jobs;
    std::unordered_set<std::string> used;
    for (const auto& [id, person] : persons) {
        if (!person.cover) {
            continue;
        }
        const std::filesystem::path path = cover_path(person);
        used.insert(path.filename().string());
        std::error_code ec;
        if (std::filesystem::exists(path, ec) ||
            covers_failed.contains(person.cover)) {
            continue;
        }
        const Face& face = faces[person.cover];
        jobs.push_back({ person.cover,
                         files[face.file],
                         face.landmarks });
    }

    if (jobs.empty()) {
        if (job_state != State::Idle && job_state != State::Scanning &&
            job_state != State::Listing) {
            finish(summary);
        }
        return;
    }
    if (job_state == State::Scanning || job_state == State::Listing) {
        return; // made after scan
    }
    job_state = State::Covers;
    Application::redraw();

    std::thread([jobs = std::move(jobs), used = std::move(used)] {
        low_priority();
        const std::filesystem::path dir = covers_dir();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::vector<uint32_t> failed;
        for (const Job& job : jobs) {
            auto entry = std::make_shared<ImageEntry>();
            entry->path = job.photo;
            ImagePtr image = FormatFactory::self().load(entry, true);
            if (!image || image->frames.empty()) {
                failed.push_back(job.face);
                continue;
            }
#ifdef HAVE_FACES
            const Pixmap thumb = FaceEngine::thumbnail(image->frames[0].pm,
                                                       job.landmarks, COVER_SIZE);
            const std::filesystem::path path =
                dir / std::format("{}-aligned.png", job.face);
            std::filesystem::path tmp = path;
            tmp += ".tmp";
            if (FormatFactory::save(thumb, {}, tmp)) {
                std::filesystem::rename(tmp, path, ec);
            } else {
                failed.push_back(job.face);
            }
#endif
        }
        // remove covers of former persons
        for (std::filesystem::directory_iterator it(dir, ec);
             !ec && it != std::filesystem::end(it); it.increment(ec)) {
            if (!used.contains(it->path().filename().string())) {
                std::error_code rm_ec;
                std::filesystem::remove(it->path(), rm_ec);
            }
        }
        Application::self().add_event(
            AppEvent::Callback { [failed = std::move(failed)] {
                // persons may be edited meanwhile: make their covers too
                People& people = People::self();
                people.covers_failed.insert(failed.begin(), failed.end());
                people.start_covers();
            } });
    }).detach();
}

void People::finish(const std::string& message)
{
    const std::string text = message; // may refer to summary
    job_state = State::Idle;
    summary.clear();
    if (on_change) {
        on_change();
    }
    if (!text.empty() && on_message) {
        on_message(text);
    }
    Application::redraw();
}
