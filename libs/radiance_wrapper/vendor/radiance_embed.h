/* radiance_embed.dll: one engine inside the calling process, behind a C ABI.
 *
 * There is no listener and no child process. Requests take the same path as the HTTP server's
 * (server/front.h, Front::forward), so every route, template, tool format and error body is the
 * server's own. One engine may be open at a time; close it before opening another. */
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(RADIANCE_EMBED_BUILD)
#define RADIANCE_EMBED_API __declspec(dllexport)
#else
#define RADIANCE_EMBED_API __declspec(dllimport)
#endif

#define RADIANCE_EMBED_ABI 1u

typedef struct radiance_embed radiance_embed;

/* The response body, whole or a chunk at a time; return 0 to stop and cancel the request. It is also
 * called with size 0 about every 25 ms while a stream is idle. */
typedef int (*radiance_embed_write)(const char* data, size_t size, void* user);

RADIANCE_EMBED_API unsigned radiance_embed_abi(void);

/* Loads a model and returns once it serves. `argv` holds engine options ("--model", "x.rad", ...),
 * with no program name. NULL on failure, with the reason in `err`. */
RADIANCE_EMBED_API radiance_embed* radiance_embed_open(int argc, const char* const* argv,
                                                       char* err, size_t err_size);

/* Runs one request. Returns the HTTP status, -1 when the caller stopped it, or 0 on an internal
 * error. `user_agent`-style headers are not needed. Safe from several threads at once. */
RADIANCE_EMBED_API int radiance_embed_request(radiance_embed* e, const char* method, const char* path,
                                              const char* body, size_t body_size,
                                              radiance_embed_write write, void* user);

/* 0 once the engine has stopped serving (a device fault, for one). */
RADIANCE_EMBED_API int radiance_embed_serving(const radiance_embed* e);

/* Stops taking requests, lets running ones finish for up to `drain_ms`, and frees the engine. */
RADIANCE_EMBED_API void radiance_embed_close(radiance_embed* e, int drain_ms);

#ifdef __cplusplus
}
#endif
