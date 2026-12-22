#pragma once

enum { GGML_BACKEND_DEVICE_TYPE_CPU = 0 };

inline void ggml_backend_load_all_from_path(const char *) {}

inline void *ggml_backend_dev_by_type(int)
{
    static int cpu;
    return &cpu;
}
