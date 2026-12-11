#ifndef EN_NOGFX_BRIDGE_H
#define EN_NOGFX_BRIDGE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct ng_handle ng_handle;
typedef struct ng_reply ng_reply;
/* Nat/row wire format shared with the PLAN adapter. No PLAN pointers cross. */
ng_reply* ng_call(const char* name, ng_handle* const* handles, size_t count,
                  const uint8_t* data, size_t size, uintptr_t session);
/* Upload-only entry point. Handle slot 1 is NULL, reserved for the separately
 * validated ByteBuffer. The caller retains/locks bytes until this returns. */
ng_reply* ng_call_buffer(const char* name, ng_handle* const* handles,
                         size_t count, const uint8_t* data, size_t size,
                         uintptr_t session, const uint8_t* bytes,
                         size_t byte_count);
void ng_reply_free(ng_reply* reply);
bool ng_reply_pending(const ng_reply* reply);
unsigned ng_reply_status(const ng_reply* reply);
const uint8_t* ng_reply_bytes(const ng_reply* reply, size_t* size);
size_t ng_reply_count(const ng_reply* reply);
ng_handle* ng_reply_take(ng_reply* reply, size_t index);
void ng_handle_free(void* handle);
size_t ng_handle_charge(const ng_handle* handle);
/* UI owner only. Collection merely queues native releases. */
void ng_poll(void);
void ng_shutdown(uintptr_t session);
/* Designates the calling thread as the nogfx Render/VM owner thread.
 * When set, render-thread affinity checks match this thread instead of the
 * OS main thread, enabling AppKit/UIKit/SDL windowing on the OS main thread
 * while Metal + the VM root actor run on a dedicated render thread. */
void ng_set_render_thread(void);
void ng_clear_render_thread(void);
bool ng_is_render_thread(void);
/* True while at least one acquired frame drawable is active (between
 * GfxAcquire returning a FrameView and GfxSubmitAndPresent / pool reset /
 * command buffer close) so the scheduler avoids triggering non-forced GC2
 * pauses while holding a drawable. */
bool ng_in_frame(void);
/* macOS split-thread host API:
 * 1. Call ng_os_main_prepare() on the OS main thread before spawning the
 *    Render/VM thread (which calls ng_set_render_thread()).
 * 2. Call ng_os_main_run() on the OS main thread to pump AppKit/SDL events
 *    into active si_host queues (waking the executor via er_gfx_wake()) and
 *    service SDL_RunOnMainThread requests until ng_os_main_stop() is called. */
void ng_os_main_prepare(void);
void ng_os_main_run(void);
void ng_os_main_stop(void);
void ng_set_wake_callback(void (*fn)(void));
#ifdef __cplusplus
}
#endif
#endif
