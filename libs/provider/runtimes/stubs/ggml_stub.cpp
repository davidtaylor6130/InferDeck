#include <ggml-backend.h>

// A machine without a graphics card, for DLLs that are tested without ggml.
extern "C" {
size_t ggml_backend_dev_count(void) { return 0; }
ggml_backend_dev_t ggml_backend_dev_get(size_t) { return nullptr; }
enum ggml_backend_dev_type ggml_backend_dev_type(ggml_backend_dev_t) { return GGML_BACKEND_DEVICE_TYPE_CPU; }
const char* ggml_backend_dev_name(ggml_backend_dev_t) { return ""; }
const char* ggml_backend_dev_description(ggml_backend_dev_t) { return ""; }
void ggml_backend_dev_memory(ggml_backend_dev_t, size_t* free, size_t* total) { *free = *total = 0; }
}
