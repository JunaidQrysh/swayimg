// SPDX-License-Identifier: MIT
// Face detection and recognition (ONNX Runtime, InsightFace models).

#pragma once

#include "pixmap.hpp"

#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

/**
 * Face engine: YOLOv5s-face detector + ArcFace recognizer.
 * Models are loaded from the data directory:
 *   $XDG_DATA_HOME/swayimg/models/yolov5s-face.onnx (head removed to accept
 *     any input size, see extra/yolov5face_dynamic.py)
 *   $XDG_DATA_HOME/swayimg/models/w600k_r50.onnx (InsightFace buffalo_l)
 * The instance is not thread safe: use one engine per thread.
 */
class FaceEngine {
public:
    /** Size of the face embedding vector. */
    static constexpr size_t EMBEDDING = 512;

    /** Detected face. */
    struct Face {
        std::array<float, 4> box;        ///< x1, y1, x2, y2 in image pixels
        std::array<float, 10> landmarks; ///< Eyes, nose, mouth corners (x, y)
        float score = 0;                 ///< Detection confidence
        float norm = 0; ///< Raw embedding norm (face quality indicator)
        std::array<float, EMBEDDING> embedding; ///< L2 normalized embedding
    };

    /**
     * Get directory with model files.
     * @return models directory
     */
    static std::filesystem::path models_dir();

    /**
     * Check if the runtime library and model files are available.
     * @param error description of the problem
     * @return true if engine can be created
     */
    static bool available(std::string& error);

    FaceEngine();
    ~FaceEngine();
    FaceEngine(const FaceEngine&) = delete;
    FaceEngine& operator=(const FaceEngine&) = delete;

    /**
     * Load models.
     * @param threads number of threads for inference
     * @param error description of the problem
     * @return false on errors
     */
    bool init(const size_t threads, std::string& error);

    /**
     * Find faces on the image and compute their embeddings.
     * @param image source image (EXIF orientation already applied)
     * @return faces large enough for recognition
     */
    std::vector<Face> process(const Pixmap& image);

    /**
     * Create square face thumbnail: head and shoulders, eyes leveled.
     * @param image source image
     * @param landmarks face landmarks
     * @param size thumbnail size
     * @return thumbnail
     */
    static Pixmap thumbnail(const Pixmap& image,
                            const std::array<float, 10>& landmarks,
                            const size_t size);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
