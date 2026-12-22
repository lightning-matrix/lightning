#pragma once

// Include the engine header (llama.h or whisper.h) first. Each engine ships its
// own ggml headers, so including one here could pick the other engine's copy.
#include <QtGlobal>

namespace lightning::ai {

// Loads plugin backends (GGML_BACKEND_DL builds) from one trusted absolute
// directory and reports whether a CPU backend exists. Built-in backends need no
// directory. ggml_backend_load_all() is unsafe: it also searches the working
// directory.
inline bool loadGgmlBackends(const char *directory)
{
    if (!directory || !*directory)
        return true;
    // ggml also loads the library this variable names.
    qunsetenv("GGML_BACKEND_PATH");
    ggml_backend_load_all_from_path(directory);
    return ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_CPU) != nullptr;
}

} // namespace lightning::ai
