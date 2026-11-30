// SPDX-License-Identifier: MIT
// Lazy loaded ONNX Runtime: the whole C API is reached through a single
// entry point, see lazylib.hpp.

#include "lazylib.hpp"

#include <onnxruntime_c_api.h>

namespace {

LazyLibrary& libonnx()
{
    static LazyLibrary lib("libonnxruntime.so.1");
    return lib;
}

} // namespace

bool Lazy::onnx()
{
    return libonnx().load();
}

// clang-format off
LAZY_STUB(libonnx, const OrtApiBase*, OrtGetApiBase, (void) noexcept, ())
// clang-format on
