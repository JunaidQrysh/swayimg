// SPDX-License-Identifier: MIT
// Face detection and recognition (ONNX Runtime, InsightFace models).

#include "faceengine.hpp"

#include "buildconf.hpp"
#include "lazylib.hpp"

#include <onnxruntime_c_api.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>

namespace {

// Model files
constexpr const char* DETECTOR_MODEL = "yolov5s-face.onnx";
constexpr const char* RECOGNIZER_MODEL = "w600k_r50.onnx";

// Max size of the detector input: large enough to find small faces in
// group photos, the detector works on any size multiple of 32
constexpr size_t DETECT_SIZE = 1280;
// Min detection confidence
constexpr float DETECT_THRESHOLD = 0.5F;
// Overlap of boxes to treat them as the same face
constexpr float NMS_THRESHOLD = 0.4F;
// Min face size (shortest side of the box) in source image pixels: smaller
// faces have too few details for reliable recognition
constexpr float MIN_FACE = 32.0F;

// Recognizer input size
constexpr size_t ALIGNED = 112;
// Positions of the landmarks on the aligned face (ArcFace template)
constexpr float TEMPLATE[10] = {
    38.2946F, 51.6963F, 73.5318F, 51.5014F, 56.0252F,
    71.7366F, 41.5493F, 92.3655F, 70.7299F, 92.2041F,
};

/** Resampling tap: source index and its weight. */
struct Tap {
    size_t index;
    float weight;
};

/**
 * Get box filter taps for resampling one axis.
 * @param src source size
 * @param dst target size
 * @return taps for each target pixel
 */
std::vector<std::vector<Tap>> box_taps(const size_t src, const size_t dst)
{
    std::vector<std::vector<Tap>> taps(dst);
    const double scale = static_cast<double>(src) / dst;
    for (size_t i = 0; i < dst; ++i) {
        const double start = i * scale;
        const double end = std::min((i + 1) * scale, static_cast<double>(src));
        if (scale <= 1.0) {
            // upscale: nearest source pixel
            const size_t idx =
                std::min(static_cast<size_t>(start + scale / 2), src - 1);
            taps[i].push_back({ idx, 1.0F });
            continue;
        }
        const double len = end - start;
        for (size_t s = static_cast<size_t>(start);
             s < src && static_cast<double>(s) < end; ++s) {
            const double overlap = std::min(end, s + 1.0) -
                std::max(start, static_cast<double>(s));
            if (overlap > 0) {
                taps[i].push_back(
                    { s, static_cast<float>(overlap / len) });
            }
        }
    }
    return taps;
}

/**
 * Resize part of the image with area averaging.
 * @param image source image
 * @param x,y,width,height source region (must be inside the image)
 * @param dst_w,dst_h target size
 * @param out output pixels: interleaved RGB floats [0, 255]
 */
void resize_area(const Pixmap& image, const size_t x, const size_t y,
                 const size_t width, const size_t height, const size_t dst_w,
                 const size_t dst_h, std::vector<float>& out)
{
    const auto htaps = box_taps(width, dst_w);
    const auto vtaps = box_taps(height, dst_h);
    out.assign(dst_w * dst_h * 3, 0.0F);
    std::vector<float> row(width * 3);

    for (size_t dy = 0; dy < dst_h; ++dy) {
        // vertical pass: weighted sum of source rows
        std::ranges::fill(row, 0.0F);
        for (const Tap& vt : vtaps[dy]) {
            const auto* src =
                static_cast<const argb_t*>(image.ptr(x, y + vt.index));
            for (size_t sx = 0; sx < width; ++sx) {
                row[sx * 3 + 0] += src[sx].r * vt.weight;
                row[sx * 3 + 1] += src[sx].g * vt.weight;
                row[sx * 3 + 2] += src[sx].b * vt.weight;
            }
        }
        // horizontal pass
        float* dst = &out[dy * dst_w * 3];
        for (size_t dx = 0; dx < dst_w; ++dx) {
            float r = 0, g = 0, b = 0;
            for (const Tap& ht : htaps[dx]) {
                r += row[ht.index * 3 + 0] * ht.weight;
                g += row[ht.index * 3 + 1] * ht.weight;
                b += row[ht.index * 3 + 2] * ht.weight;
            }
            dst[dx * 3 + 0] = r;
            dst[dx * 3 + 1] = g;
            dst[dx * 3 + 2] = b;
        }
    }
}

/** Intersection over union of two boxes. */
float iou(const std::array<float, 4>& a, const std::array<float, 4>& b)
{
    const float x1 = std::max(a[0], b[0]);
    const float y1 = std::max(a[1], b[1]);
    const float x2 = std::min(a[2], b[2]);
    const float y2 = std::min(a[3], b[3]);
    const float inter = std::max(0.0F, x2 - x1) * std::max(0.0F, y2 - y1);
    const float area_a = (a[2] - a[0]) * (a[3] - a[1]);
    const float area_b = (b[2] - b[0]) * (b[3] - b[1]);
    const float uni = area_a + area_b - inter;
    return uni > 0 ? inter / uni : 0;
}

/** Similarity transform: u = c*x - s*y + tx, v = s*x + c*y + ty. */
struct Similarity {
    float c, s, tx, ty;
};

/**
 * Least squares similarity transform from landmarks to the template.
 * @param pts face landmarks
 * @return transform
 */
Similarity estimate_similarity(const std::array<float, 10>& pts)
{
    constexpr size_t n = 5;
    float msx = 0, msy = 0, mdx = 0, mdy = 0;
    for (size_t i = 0; i < n; ++i) {
        msx += pts[i * 2];
        msy += pts[i * 2 + 1];
        mdx += TEMPLATE[i * 2];
        mdy += TEMPLATE[i * 2 + 1];
    }
    msx /= n;
    msy /= n;
    mdx /= n;
    mdy /= n;

    float a = 0, b = 0, var = 0;
    for (size_t i = 0; i < n; ++i) {
        const float sx = pts[i * 2] - msx;
        const float sy = pts[i * 2 + 1] - msy;
        const float dx = TEMPLATE[i * 2] - mdx;
        const float dy = TEMPLATE[i * 2 + 1] - mdy;
        a += sx * dx + sy * dy;
        b += sx * dy - sy * dx;
        var += sx * sx + sy * sy;
    }
    Similarity tr {};
    if (var <= 0) {
        tr.c = 1;
        return tr;
    }
    tr.c = a / var;
    tr.s = b / var;
    tr.tx = mdx - (tr.c * msx - tr.s * msy);
    tr.ty = mdy - (tr.s * msx + tr.c * msy);
    return tr;
}

/**
 * Warp face to the aligned crop.
 * Supersampled bilinear interpolation: large faces are averaged instead of
 * aliased, pixels outside the image are black (as in model training) or
 * repeat the image edge.
 * @param image source image
 * @param tr transform from image to the aligned crop
 * @param out output: interleaved RGB floats, size x size
 * @param size output size
 * @param edges true to repeat edge pixels instead of black
 */
void warp_face(const Pixmap& image, const Similarity& tr,
               std::vector<float>& out, const size_t size = ALIGNED,
               const bool edges = false)
{
    const float det = tr.c * tr.c + tr.s * tr.s;
    // inverse transform
    const float ic = tr.c / det;
    const float is = tr.s / det;
    const float src_per_dst = 1.0F / std::sqrt(det);
    const size_t ss = std::clamp<size_t>(
        static_cast<size_t>(std::ceil(src_per_dst)), 1, 8);
    const float inv_ss = 1.0F / static_cast<float>(ss * ss);

    const auto w = static_cast<ssize_t>(image.width());
    const auto h = static_cast<ssize_t>(image.height());
    const auto pixel = [&](ssize_t px, ssize_t py, float rgb[3]) {
        if (px < 0 || py < 0 || px >= w || py >= h) {
            if (!edges) {
                rgb[0] = rgb[1] = rgb[2] = 0;
                return;
            }
            px = std::clamp<ssize_t>(px, 0, w - 1);
            py = std::clamp<ssize_t>(py, 0, h - 1);
        }
        const argb_t& p = image.at(px, py);
        rgb[0] = p.r;
        rgb[1] = p.g;
        rgb[2] = p.b;
    };

    out.assign(size * size * 3, 0.0F);
    for (size_t v = 0; v < size; ++v) {
        for (size_t u = 0; u < size; ++u) {
            float acc[3] = { 0, 0, 0 };
            for (size_t sv = 0; sv < ss; ++sv) {
                for (size_t su = 0; su < ss; ++su) {
                    const float du = u + (su + 0.5F) / ss - 0.5F - tr.tx;
                    const float dv = v + (sv + 0.5F) / ss - 0.5F - tr.ty;
                    const float x = ic * du + is * dv;
                    const float y = -is * du + ic * dv;
                    const float fx0 = std::floor(x);
                    const float fy0 = std::floor(y);
                    const float fx = x - fx0;
                    const float fy = y - fy0;
                    const auto x0 = static_cast<ssize_t>(fx0);
                    const auto y0 = static_cast<ssize_t>(fy0);
                    float p00[3], p01[3], p10[3], p11[3];
                    pixel(x0, y0, p00);
                    pixel(x0 + 1, y0, p01);
                    pixel(x0, y0 + 1, p10);
                    pixel(x0 + 1, y0 + 1, p11);
                    for (size_t c = 0; c < 3; ++c) {
                        const float top = p00[c] + (p01[c] - p00[c]) * fx;
                        const float bot = p10[c] + (p11[c] - p10[c]) * fx;
                        acc[c] += top + (bot - top) * fy;
                    }
                }
            }
            float* dst = &out[(v * size + u) * 3];
            dst[0] = acc[0] * inv_ss;
            dst[1] = acc[1] * inv_ss;
            dst[2] = acc[2] * inv_ss;
        }
    }
}

} // namespace

/** ONNX Runtime session with its I/O description. */
struct Session {
    OrtSession* session = nullptr;
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    std::vector<int64_t> input_shape;
};

struct FaceEngine::Impl {
    const OrtApi* api = nullptr;
    OrtEnv* env = nullptr;
    OrtMemoryInfo* memory = nullptr;
    Session detector;
    Session recognizer;

    ~Impl()
    {
        if (!api) {
            return;
        }
        for (Session* s : { &detector, &recognizer }) {
            if (s->session) {
                api->ReleaseSession(s->session);
            }
        }
        if (memory) {
            api->ReleaseMemoryInfo(memory);
        }
        if (env) {
            api->ReleaseEnv(env);
        }
    }

    /** Check status, get error message. */
    bool check(OrtStatus* status, std::string& error) const
    {
        if (!status) {
            return true;
        }
        error = api->GetErrorMessage(status);
        api->ReleaseStatus(status);
        return false;
    }

    /** Load model. */
    bool load(Session& s, const std::filesystem::path& path,
              const size_t threads, std::string& error)
    {
        OrtSessionOptions* opts = nullptr;
        if (!check(api->CreateSessionOptions(&opts), error)) {
            return false;
        }
        bool ok = check(api->SetIntraOpNumThreads(
                            opts, static_cast<int>(threads)),
                        error) &&
            check(api->SetInterOpNumThreads(opts, 1), error) &&
            check(api->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL),
                  error) &&
            // don't burn CPU between runs: image decoding runs in parallel
            check(api->AddSessionConfigEntry(
                      opts, "session.intra_op.allow_spinning", "0"),
                  error) &&
            check(api->CreateSession(env, path.c_str(), opts, &s.session),
                  error);
        api->ReleaseSessionOptions(opts);
        if (!ok) {
            error = std::format("{}: {}", path.filename().string(), error);
            return false;
        }

        OrtAllocator* alloc = nullptr;
        if (!check(api->GetAllocatorWithDefaultOptions(&alloc), error)) {
            return false;
        }
        size_t count = 0;
        if (!check(api->SessionGetInputCount(s.session, &count), error)) {
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            char* name = nullptr;
            if (!check(api->SessionGetInputName(s.session, i, alloc, &name),
                       error)) {
                return false;
            }
            s.inputs.emplace_back(name);
            check(api->AllocatorFree(alloc, name), error);
        }
        if (!check(api->SessionGetOutputCount(s.session, &count), error)) {
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            char* name = nullptr;
            if (!check(api->SessionGetOutputName(s.session, i, alloc, &name),
                       error)) {
                return false;
            }
            s.outputs.emplace_back(name);
            check(api->AllocatorFree(alloc, name), error);
        }

        // input shape (-1 for dynamic dimensions)
        OrtTypeInfo* type = nullptr;
        if (!check(api->SessionGetInputTypeInfo(s.session, 0, &type), error)) {
            return false;
        }
        const OrtTensorTypeAndShapeInfo* tensor = nullptr;
        size_t dims = 0;
        ok = check(api->CastTypeInfoToTensorInfo(type, &tensor), error) &&
            check(api->GetDimensionsCount(tensor, &dims), error);
        if (ok) {
            s.input_shape.resize(dims);
            ok = check(api->GetDimensions(tensor, s.input_shape.data(), dims),
                       error);
        }
        api->ReleaseTypeInfo(type);
        if (ok && (s.inputs.size() != 1 || s.input_shape.size() != 4)) {
            error = std::format("{}: unexpected model inputs",
                                path.filename().string());
            ok = false;
        }
        return ok;
    }

    /** Output tensor. */
    struct Output {
        std::vector<int64_t> shape;
        std::vector<float> data;
    };

    /** Run model. */
    bool run(Session& s, std::vector<float>& input,
             const std::vector<int64_t>& shape, std::vector<Output>& result,
             std::string& error)
    {
        OrtValue* in = nullptr;
        if (!check(api->CreateTensorWithDataAsOrtValue(
                       memory, input.data(), input.size() * sizeof(float),
                       shape.data(), shape.size(),
                       ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &in),
                   error)) {
            return false;
        }
        const char* in_name = s.inputs[0].c_str();
        std::vector<const char*> out_names;
        for (const auto& it : s.outputs) {
            out_names.push_back(it.c_str());
        }
        std::vector<OrtValue*> outs(s.outputs.size(), nullptr);
        bool ok = check(api->Run(s.session, nullptr, &in_name, &in, 1,
                                 out_names.data(), out_names.size(),
                                 outs.data()),
                        error);
        api->ReleaseValue(in);

        result.resize(outs.size());
        for (size_t i = 0; ok && i < outs.size(); ++i) {
            OrtTensorTypeAndShapeInfo* info = nullptr;
            size_t dims = 0;
            size_t count = 0;
            float* data = nullptr;
            ok = check(api->GetTensorTypeAndShape(outs[i], &info), error);
            if (ok) {
                ok = check(api->GetDimensionsCount(info, &dims), error);
                result[i].shape.resize(dims);
                ok = ok &&
                    check(api->GetDimensions(info, result[i].shape.data(),
                                             dims),
                          error) &&
                    check(api->GetTensorShapeElementCount(info, &count),
                          error);
                api->ReleaseTensorTypeAndShapeInfo(info);
            }
            ok = ok &&
                check(api->GetTensorMutableData(
                          outs[i], reinterpret_cast<void**>(&data)),
                      error);
            if (ok) {
                result[i].data.assign(data, data + count);
            }
        }
        for (OrtValue* v : outs) {
            if (v) {
                api->ReleaseValue(v);
            }
        }
        return ok;
    }

    /** Detect faces: boxes, landmarks and scores (YOLOv5-face). */
    std::vector<Face> detect(const Pixmap& image)
    {
        const size_t img_w = image.width();
        const size_t img_h = image.height();

        // input: fit into DETECT_SIZE, padded to a multiple of the max stride
        const double scale = std::min(
            1.0, static_cast<double>(DETECT_SIZE) / std::max(img_w, img_h));
        const size_t scaled_w = std::max<size_t>(
            1, static_cast<size_t>(std::lround(img_w * scale)));
        const size_t scaled_h = std::max<size_t>(
            1, static_cast<size_t>(std::lround(img_h * scale)));
        const size_t in_w = (scaled_w + 31) / 32 * 32;
        const size_t in_h = (scaled_h + 31) / 32 * 32;

        std::vector<float> rgb;
        resize_area(image, 0, 0, img_w, img_h, scaled_w, scaled_h, rgb);

        // planar RGB [0, 1], gray padding at right/bottom (as in training)
        std::vector<float> input(3 * in_w * in_h, 114.0F / 255.0F);
        const size_t plane = in_w * in_h;
        for (size_t y = 0; y < scaled_h; ++y) {
            for (size_t x = 0; x < scaled_w; ++x) {
                const float* px = &rgb[(y * scaled_w + x) * 3];
                const size_t idx = y * in_w + x;
                input[idx] = px[0] / 255.0F;
                input[plane + idx] = px[1] / 255.0F;
                input[plane * 2 + idx] = px[2] / 255.0F;
            }
        }

        std::vector<Output> outs;
        std::string error;
        if (!run(detector, input,
                 { 1, 3, static_cast<int64_t>(in_h),
                   static_cast<int64_t>(in_w) },
                 outs, error) ||
            outs.size() != 3) {
            return {};
        }

        // raw head outputs for strides 8, 16, 32: [1, anchors * 16, H, W],
        // values: x, y, w, h, objectness, 5 landmarks (x, y), class
        constexpr size_t ANCHORS = 3;
        constexpr size_t VALUES = 16;
        constexpr float anchors[3][ANCHORS * 2] = {
            { 4, 5, 8, 10, 13, 16 },
            { 23, 29, 43, 55, 73, 105 },
            { 146, 217, 231, 300, 335, 433 },
        };
        const auto sigmoid = [](const float v) {
            return 1.0F / (1.0F + std::exp(-v));
        };
        const auto inv = static_cast<float>(1.0 / scale);

        std::vector<Face> faces;
        for (size_t l = 0; l < 3; ++l) {
            const size_t stride = 8U << l;
            const size_t grid_w = in_w / stride;
            const size_t grid_h = in_h / stride;
            const std::vector<float>& data = outs[l].data;
            if (data.size() != ANCHORS * VALUES * grid_w * grid_h) {
                continue;
            }
            const size_t cells = grid_w * grid_h;
            const auto fs = static_cast<float>(stride);
            for (size_t a = 0; a < ANCHORS; ++a) {
                const float aw = anchors[l][a * 2];
                const float ah = anchors[l][a * 2 + 1];
                const float* base = &data[a * VALUES * cells];
                for (size_t cell = 0; cell < cells; ++cell) {
                    const auto val = [base, cells, cell](const size_t k) {
                        return base[k * cells + cell];
                    };
                    const float score = sigmoid(val(4)) * sigmoid(val(15));
                    if (score < DETECT_THRESHOLD) {
                        continue;
                    }
                    const auto gx = static_cast<float>(cell % grid_w);
                    const auto gy = static_cast<float>(cell / grid_w);
                    const float cx = (sigmoid(val(0)) * 2 - 0.5F + gx) * fs;
                    const float cy = (sigmoid(val(1)) * 2 - 0.5F + gy) * fs;
                    const float bw = std::pow(sigmoid(val(2)) * 2, 2.0F) * aw;
                    const float bh = std::pow(sigmoid(val(3)) * 2, 2.0F) * ah;

                    Face face;
                    face.score = score;
                    face.box = { (cx - bw / 2) * inv, (cy - bh / 2) * inv,
                                 (cx + bw / 2) * inv, (cy + bh / 2) * inv };
                    for (size_t p = 0; p < 5; ++p) {
                        face.landmarks[p * 2] =
                            (val(5 + p * 2) * aw + gx * fs) * inv;
                        face.landmarks[p * 2 + 1] =
                            (val(6 + p * 2) * ah + gy * fs) * inv;
                    }
                    faces.push_back(face);
                }
            }
        }

        // non maximum suppression
        std::ranges::sort(faces, [](const Face& a, const Face& b) {
            return a.score > b.score;
        });
        std::vector<Face> result;
        for (const Face& face : faces) {
            bool dup = false;
            for (const Face& kept : result) {
                if (iou(face.box, kept.box) > NMS_THRESHOLD) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                result.push_back(face);
            }
        }

        // drop faces too small for recognition
        std::erase_if(result, [](const Face& face) {
            return std::min(face.box[2] - face.box[0],
                            face.box[3] - face.box[1]) < MIN_FACE;
        });
        return result;
    }

    /** Compute embedding of the face. */
    bool embed(const Pixmap& image, Face& face)
    {
        std::vector<float> crop;
        warp_face(image, estimate_similarity(face.landmarks), crop);

        // batch of original and mirrored faces (if the model allows)
        const bool batch = recognizer.input_shape[0] <= 0;
        constexpr size_t plane = ALIGNED * ALIGNED;
        std::vector<float> input(plane * 3 * 2);
        for (size_t y = 0; y < ALIGNED; ++y) {
            for (size_t x = 0; x < ALIGNED; ++x) {
                const float* px = &crop[(y * ALIGNED + x) * 3];
                const size_t idx = y * ALIGNED + x;
                const size_t mirror = y * ALIGNED + (ALIGNED - 1 - x);
                for (size_t c = 0; c < 3; ++c) {
                    const float v = (px[c] - 127.5F) / 127.5F;
                    input[c * plane + idx] = v;
                    input[plane * 3 + c * plane + mirror] = v;
                }
            }
        }

        std::vector<float> emb_orig;
        std::vector<float> emb_flip;
        std::vector<Output> outs;
        std::string error;
        if (batch) {
            if (!run(recognizer, input, { 2, 3, ALIGNED, ALIGNED }, outs,
                     error) ||
                outs.empty() || outs[0].data.size() != EMBEDDING * 2) {
                return false;
            }
            emb_orig.assign(outs[0].data.begin(),
                            outs[0].data.begin() + EMBEDDING);
            emb_flip.assign(outs[0].data.begin() + EMBEDDING,
                            outs[0].data.end());
        } else {
            std::vector<float> one(input.begin(), input.begin() + plane * 3);
            if (!run(recognizer, one, { 1, 3, ALIGNED, ALIGNED }, outs,
                     error) ||
                outs.empty() || outs[0].data.size() != EMBEDDING) {
                return false;
            }
            emb_orig = outs[0].data;
            one.assign(input.begin() + plane * 3, input.end());
            if (!run(recognizer, one, { 1, 3, ALIGNED, ALIGNED }, outs,
                     error) ||
                outs.empty() || outs[0].data.size() != EMBEDDING) {
                return false;
            }
            emb_flip = outs[0].data;
        }

        double norm = 0;
        double sum_norm = 0;
        for (size_t i = 0; i < EMBEDDING; ++i) {
            norm += emb_orig[i] * emb_orig[i];
            const float sum = emb_orig[i] + emb_flip[i];
            face.embedding[i] = sum;
            sum_norm += sum * sum;
        }
        face.norm = static_cast<float>(std::sqrt(norm));
        sum_norm = std::sqrt(sum_norm);
        if (sum_norm <= 0) {
            return false;
        }
        for (float& v : face.embedding) {
            v = static_cast<float>(v / sum_norm);
        }
        return true;
    }
};

/** Check if directory contains all model files. */
static bool has_models(const std::filesystem::path& dir)
{
    std::error_code ec;
    return !dir.empty() &&
        std::filesystem::is_regular_file(dir / DETECTOR_MODEL, ec) &&
        std::filesystem::is_regular_file(dir / RECOGNIZER_MODEL, ec);
}

std::filesystem::path FaceEngine::models_dir()
{
    // user directory overrides models installed by meson
    std::filesystem::path user;
    const char* xdg = std::getenv("XDG_DATA_HOME");
    const char* home = std::getenv("HOME");
    if (xdg && *xdg) {
        user = std::filesystem::path(xdg) / "swayimg" / "models";
    } else if (home) {
        user = std::filesystem::path(home) / ".local/share/swayimg/models";
    }
    for (const std::filesystem::path& dir :
         { user, std::filesystem::path(FACE_MODELS_DIR),
           std::filesystem::path(FACE_MODELS_BUILD_DIR) }) {
        if (has_models(dir)) {
            return dir;
        }
    }
    return user.empty() ? std::filesystem::path(FACE_MODELS_DIR) : user;
}

bool FaceEngine::available(std::string& error)
{
    if (!has_models(models_dir())) {
        error = std::format("Models {} and {} not found in {}",
                            DETECTOR_MODEL, RECOGNIZER_MODEL,
                            models_dir().string());
        return false;
    }
    if (!Lazy::onnx()) {
        error = "ONNX Runtime library not found";
        return false;
    }
    return true;
}

FaceEngine::FaceEngine()
    : impl(std::make_unique<Impl>())
{
}

FaceEngine::~FaceEngine() = default;

bool FaceEngine::init(const size_t threads, std::string& error)
{
    if (!available(error)) {
        return false;
    }
    Impl& im = *impl;
    const OrtApiBase* base = OrtGetApiBase();
    im.api = base ? base->GetApi(ORT_API_VERSION) : nullptr;
    if (!im.api) {
        error = "Unsupported ONNX Runtime version";
        return false;
    }
    if (!im.check(im.api->CreateEnv(ORT_LOGGING_LEVEL_ERROR, "swayimg",
                                    &im.env),
                  error) ||
        !im.check(im.api->CreateCpuMemoryInfo(OrtArenaAllocator,
                                              OrtMemTypeDefault, &im.memory),
                  error)) {
        return false;
    }
    const std::filesystem::path dir = models_dir();
    return im.load(im.detector, dir / DETECTOR_MODEL, threads, error) &&
        im.load(im.recognizer, dir / RECOGNIZER_MODEL, threads, error);
}

std::vector<FaceEngine::Face> FaceEngine::process(const Pixmap& image)
{
    if (!impl->api || !image || image.width() < MIN_FACE ||
        image.height() < MIN_FACE) {
        return {};
    }
    std::vector<Face> faces = impl->detect(image);
    std::erase_if(faces, [this, &image](Face& face) {
        return !impl->embed(image, face);
    });
    return faces;
}

Pixmap FaceEngine::thumbnail(const Pixmap& image,
                             const std::array<float, 10>& landmarks,
                             const size_t size)
{
    // crop around the face center (between eyes and mouth), its size is
    // relative to the eyes-mouth distance: stable for any head size
    const float eye_x = (landmarks[0] + landmarks[2]) / 2;
    const float eye_y = (landmarks[1] + landmarks[3]) / 2;
    const float mouth_x = (landmarks[6] + landmarks[8]) / 2;
    const float mouth_y = (landmarks[7] + landmarks[9]) / 2;
    const float dist = std::max(
        1.0F, std::hypot(mouth_x - eye_x, mouth_y - eye_y));
    const float cx = eye_x + (mouth_x - eye_x) * 0.35F;
    const float cy = eye_y + (mouth_y - eye_y) * 0.35F;
    const float side = dist * 4.2F;

    // rotate to make eyes horizontal
    const float angle = std::atan2(landmarks[3] - landmarks[1],
                                   landmarks[2] - landmarks[0]);
    const float scale = static_cast<float>(size) / side;
    Similarity tr {};
    tr.c = scale * std::cos(-angle);
    tr.s = scale * std::sin(-angle);
    tr.tx = static_cast<float>(size) / 2 - (tr.c * cx - tr.s * cy);
    tr.ty = static_cast<float>(size) / 2 - (tr.s * cx + tr.c * cy);

    std::vector<float> rgb;
    warp_face(image, tr, rgb, size, true);
    Pixmap pm;
    pm.create(Pixmap::ARGB, size, size, false);
    for (size_t py = 0; py < size; ++py) {
        for (size_t px = 0; px < size; ++px) {
            const float* src = &rgb[(py * size + px) * 3];
            argb_t& dst = pm.at(px, py);
            dst.a = 0xff;
            dst.r = static_cast<uint8_t>(std::clamp(src[0] + 0.5F, 0.F, 255.F));
            dst.g = static_cast<uint8_t>(std::clamp(src[1] + 0.5F, 0.F, 255.F));
            dst.b = static_cast<uint8_t>(std::clamp(src[2] + 0.5F, 0.F, 255.F));
        }
    }
    return pm;
}
