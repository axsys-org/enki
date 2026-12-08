#include "plan/wormhole.h"

#include <stdlib.h>

#include "axsys/assume.h"
#include "host_internal.h"
#include "internal.h"
#include "plan/build.h"

typedef struct pl_wormhole_box {
  uint64_t token;
  bool closed;
} pl_wormhole_box;

static const char pl_wormhole_token_type;

static void pl_wormhole_box_drop(void* ctx) {
  pl_wormhole_box* box = ctx;
  if (!box->closed) {
    box->closed = true;
    pl_host_token_release(box->token);
  }
  free(box);
}

static pl_wormhole_box* pl_wormhole_box_get(pl_val v) {
  void* data = pl_wormhole_data(v, &pl_wormhole_token_type);
  if (data == NULL)
    return NULL;
  pl_wormhole_box* box = NULL;
  memcpy(&box, data, sizeof(box));
  return box;
}

bool pl_wormhole_has_token(pl_val v) {
  return pl_wormhole_box_get(v) != NULL;
}

bool pl_wormhole_is_closed(pl_val wormhole) {
  pl_wormhole_box* box = pl_wormhole_box_get(wormhole);
  ax_assume(box != NULL, "pl_wormhole_is_closed: not a token wormhole");
  return box->closed;
}

uint64_t pl_wormhole_token(pl_val wormhole) {
  pl_wormhole_box* box = pl_wormhole_box_get(wormhole);
  ax_assume(box != NULL, "pl_wormhole_token: not a token wormhole");
  ax_assume(!box->closed, "pl_wormhole_token: wormhole is closed");
  return box->token;
}

pl_val pl_wormhole_adopt(pl_thread* t, uint64_t token) {
  ax_assume(pl_host_is_installed(), "pl_wormhole_adopt: host not installed");
  pl_wormhole_box* box = malloc(sizeof(*box));
  ax_assume(box != NULL, "oom");
  box->token = token;
  box->closed = false;
  return pl_mk_resource(t, &pl_wormhole_token_type, &box, sizeof(box),
                        pl_wormhole_box_drop, box);
}

pl_val pl_wormhole_clone(pl_thread* t, pl_val wormhole) {
  pl_wormhole_box* box = pl_wormhole_box_get(wormhole);
  ax_assume(box != NULL, "pl_wormhole_clone: not a token wormhole");
  ax_assume(!box->closed, "pl_wormhole_clone: wormhole is closed");
  uint64_t token = box->token;
  pl_host_token_retain(token);
  return pl_wormhole_adopt(t, token);
}

void pl_wormhole_close(pl_val wormhole) {
  pl_wormhole_box* box = pl_wormhole_box_get(wormhole);
  ax_assume(box != NULL, "pl_wormhole_close: not a token wormhole");
  if (box->closed)
    return;
  box->closed = true;
  pl_host_token_release(box->token);
}
