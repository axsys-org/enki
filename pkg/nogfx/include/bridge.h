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
#ifdef __cplusplus
}
#endif
#endif
