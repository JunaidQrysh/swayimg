// SPDX-License-Identifier: MIT
// Freedesktop.org thumbnail cache reader.
// https://specifications.freedesktop.org/thumbnail-spec/latest/

#pragma once

#include "pixmap.hpp"

#include <filesystem>

namespace FdoThumb {

/**
 * Load a valid thumbnail for the file from the freedesktop thumbnail cache
 * ($XDG_CACHE_HOME/thumbnails/x-large).
 * The thumbnail is accepted only if its Thumb::URI and Thumb::MTime match
 * the origin file.
 * @param path path to the origin image file
 * @param orig output size of the origin image (Thumb::Image::Width/Height),
 *             zero size if not specified in the thumbnail
 * @return thumbnail pixmap or empty pixmap if not found/invalid
 */
Pixmap load(const std::filesystem::path& path, Size* orig = nullptr);

/**
 * Generate x-large thumbnail for the file with an external thumbnailer.
 * The thumbnailer is executed as `<thumbnailer> -j 1 -s x-large <path>`
 * and must save the thumbnail to the freedesktop cache.
 * Blocks until the thumbnailer exits, use from a background thread.
 * @param thumbnailer path to the thumbnailer executable
 * @param path path to the origin image file
 * @return true if the thumbnailer succeeded
 */
bool generate(const std::filesystem::path& thumbnailer,
              const std::filesystem::path& path);

} // namespace FdoThumb
