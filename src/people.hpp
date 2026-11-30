// SPDX-License-Identifier: MIT
// People: faces found in the library photos grouped by person.

#pragma once

#include "pathhash.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/**
 * People.
 * Faces are found by a manually started scan (see FaceEngine), their
 * embeddings are stored in the data directory. Faces are grouped into
 * persons by clustering: persons named or edited by the user are kept
 * across scans, other ones are rebuilt after each scan.
 * All methods must be called from the main thread.
 */
class People {
public:
    /** Folder to scan. */
    struct Root {
        std::filesystem::path path; ///< Directory
        bool recursive;             ///< Include nested folders
    };

    /** Filter of files to scan (called in background). */
    using Filter = std::function<bool(const std::filesystem::path&)>;

    /** Person. */
    struct Person {
        uint32_t id = 0;             ///< Person id
        std::string name;            ///< Name (empty if not named)
        bool pinned = false;         ///< Confirmed by the user
        bool hidden = false;         ///< Hidden from the People view
        uint32_t cover = 0;          ///< Face used as the cover (by grouping)
        std::vector<uint32_t> faces; ///< Faces of the person
        size_t photos = 0;           ///< Number of photos
    };

    /** Background job state. */
    enum class State : uint8_t {
        Idle,     ///< Nothing in progress
        Listing,  ///< Searching for photos
        Scanning, ///< Finding faces
        Grouping, ///< Clustering faces
        Covers,   ///< Making cover thumbnails
    };

    /**
     * Get global instance.
     * @return instance
     */
    static People& self();

    /**
     * Check if face recognition is supported by this build.
     * @return true if supported
     */
    static bool supported();

    /** Load saved data (once). */
    void load();

    /** Load saved data in background (once), see on_update. */
    void preload();

    /**
     * Check if saved data is loaded.
     * @return true if loaded
     */
    [[nodiscard]] bool is_loaded() const { return loaded; }

    /**
     * Start scanning photos for faces.
     * @param roots folders to scan
     * @param filter filter of files to scan
     * @param error description of the problem
     * @return false if scan can't be started
     */
    bool start_scan(std::vector<Root> roots, Filter filter,
                    std::string& error);

    /** Stop scanning: faces found so far are saved and grouped. */
    void stop_scan();

    /**
     * Get current state.
     * @return state
     */
    [[nodiscard]] State state() const { return job_state; }

    /**
     * Check if stop was requested.
     * @return true if scan is stopping
     */
    [[nodiscard]] bool stopping() const { return stop_flag; }

    /**
     * Get scan progress.
     * @return number of processed and total files
     */
    [[nodiscard]] std::pair<size_t, size_t> progress() const
    {
        return { scan_done.load(), scan_total.load() };
    }

    /**
     * Get persons: named first, then by number of photos.
     * @param hidden true to get hidden persons instead of visible ones
     * @return persons
     */
    [[nodiscard]] std::vector<const Person*>
    list(const bool hidden = false) const;

    /**
     * Get persons shown in the People view who are on the photo.
     * @param path photo path
     * @return persons sorted by number of photos (descending)
     */
    [[nodiscard]] std::vector<const Person*>
    persons_on(const std::filesystem::path& path) const;

    /**
     * Get person.
     * @param id person id
     * @return person or nullptr if not found
     */
    [[nodiscard]] const Person* find(const uint32_t id) const;

    /**
     * Get photos of the person.
     * @param id person id
     * @return photo paths
     */
    [[nodiscard]] std::vector<std::filesystem::path>
    photos(const uint32_t id) const;

    /**
     * Get the photo the cover face of the person was taken from.
     * @param person person
     * @return photo path, empty if unknown
     */
    [[nodiscard]] std::filesystem::path
    cover_photo(const Person& person) const;

    /**
     * Get path of the cover thumbnail of the person.
     * @param person person
     * @return thumbnail path (may not exist yet)
     */
    [[nodiscard]] static std::filesystem::path
    cover_path(const Person& person);

    /**
     * Check if any photo was scanned.
     * @return true if face index exists
     */
    [[nodiscard]] bool scanned() const { return !files.empty(); }

    /**
     * Set name of the person. If another person already has this name, the
     * persons are merged.
     * @param id person id
     * @param name new name
     * @return id of the resulting person
     */
    uint32_t rename(const uint32_t id, const std::string& name);

    /**
     * Merge persons.
     * @param ids persons to merge, the first one is kept
     * @return id of the resulting person
     */
    uint32_t merge(const std::vector<uint32_t>& ids);

    /**
     * Remove photos from the person: faces of the person on these photos are
     * never grouped with the person again.
     * @param id person id
     * @param paths photos to remove
     */
    void remove_photos(const uint32_t id,
                       const std::vector<std::filesystem::path>& paths);

    /**
     * Hide/show person in the People view.
     * @param id person id
     * @param hide true to hide
     */
    void set_hidden(const uint32_t id, const bool hide);

    /** Change handler: persons changed by a background job. */
    std::function<void()> on_change;

    /** Message handler: job finished or failed. */
    std::function<void(const std::string&)> on_message;

    /** Update handler: persons rebuilt (loaded, edited or regrouped). */
    std::function<void()> on_update;

    /** Face (without embedding). */
    struct Face {
        uint32_t file = 0;   ///< Index of the photo in files
        float box[4] = {};   ///< Face box on the photo
        std::array<float, 10> landmarks = {}; ///< Eyes, nose, mouth corners
        float quality = 0;   ///< Quality score for the cover choice
        uint32_t person = 0; ///< Person id, 0 if not assigned
    };

    /** Faces index loaded from disk (without embeddings). */
    struct Index {
        std::vector<std::filesystem::path> files;  ///< Photos
        std::unordered_map<uint32_t, Face> faces;  ///< Faces by id
    };

    /** State passed to the background clustering. */
    struct Snapshot {
        uint64_t generation = 0;                        ///< Changes counter
        uint32_t next_person = 1;                       ///< Next person id
        std::unordered_map<uint32_t, Person> persons;   ///< Persons
        std::unordered_map<uint32_t, uint32_t> assign;  ///< Face to person
        std::vector<std::pair<uint32_t, uint32_t>> rejects; ///< Face, person
    };

private:
    /** Saved data read from disk. */
    struct Saved {
        std::vector<std::filesystem::path> files;     ///< Photos
        std::unordered_map<uint32_t, Face> faces;     ///< Faces by id
        std::unordered_map<uint32_t, Person> persons; ///< Persons by id
        std::vector<std::pair<uint32_t, uint32_t>> rejects; ///< Face, person
        uint32_t next_person = 1;                     ///< Next person id
    };

    /**
     * Read saved data (any thread).
     * @return saved data
     */
    static Saved read_saved();

    /**
     * Read persons and assignments.
     * @param data saved data with faces loaded, receives persons
     */
    static void read_people(Saved& data);

    /**
     * Apply saved data.
     * @param data saved data
     */
    void apply_saved(Saved data);

    /** Save persons and assignments. */
    void save_people() const;

    /** Rebuild faces lists, covers and photo counters of persons. */
    void update_persons();

    /**
     * Check if person is listed in the People view (hidden or not).
     * @param person person to check
     * @return true if listed
     */
    [[nodiscard]] static bool listed(const Person& person);

    /**
     * Mark person as edited by the user.
     * @param id person id
     */
    void pin(const uint32_t id);

    /** Persons changed by the user. */
    void edited();

    /**
     * Apply new faces index (scan finished).
     * @param index new index
     * @param message scan summary
     */
    void apply_index(Index index, const std::string& message);

    /**
     * Apply clustering results.
     * @param result new persons and assignments
     */
    void apply_groups(Snapshot result);

    /** Start grouping faces. */
    void start_grouping();

    /** Make missing cover thumbnails in background. */
    void start_covers();

    /**
     * Finish job.
     * @param message message to show
     */
    void finish(const std::string& message);

private:
    bool loaded = false;                          ///< Data loaded
    bool preloading = false;                      ///< Background load started
    std::vector<std::filesystem::path> files;     ///< Photos
    std::unordered_map<uint32_t, Face> faces;     ///< Faces by id
    std::unordered_map<uint32_t, Person> persons; ///< Persons by id
    PathMap<std::vector<uint32_t>> file_persons;  ///< Persons on photos
    std::vector<std::pair<uint32_t, uint32_t>>
        rejects;              ///< Faces removed from persons: face, person
    uint32_t next_person = 1; ///< Next person id
    uint64_t generation = 0;  ///< Changes counter of persons
    std::string summary;      ///< Message of the finished scan
    std::unordered_set<uint32_t>
        covers_failed;        ///< Faces of covers that can't be made

    std::atomic<State> job_state = State::Idle; ///< Current job
    std::atomic<bool> stop_flag = false;        ///< Stop request
    std::atomic<size_t> scan_done = 0;          ///< Processed files
    std::atomic<size_t> scan_total = 0;         ///< Files to process
};
