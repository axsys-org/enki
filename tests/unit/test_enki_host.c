#include "test.h"

#include "enki/actor.h"
#include "plan/host.h"
#include "plan/store.h"

static pl_val embedded_effect(void* ctx, void* scope, pl_thread* t,
                              pl_host_op op, size_t argbase) {
  (void)ctx;
  (void)scope;
  (void)t;
  (void)op;
  (void)argbase;
  return 0;
}

static void embedded_token(void* ctx, uint64_t token) {
  (void)ctx;
  (void)token;
}

TEST(actor_host, scheduler_preserves_embedded_host) {
  int marker = 0;
  const pl_host embedded = {
      .ctx = &marker,
      .effect = embedded_effect,
      .retain = embedded_token,
      .release = embedded_token,
  };
  pl_host_install(&embedded);

  pl_store* store = pl_store_new_mem();
  er_scheduler* sys = er_scheduler_new(store, (er_config){0});
  const pl_host* installed = pl_host_get();

  ASSERT_NOT_NULL(installed);
  ASSERT_EQ(installed->ctx, embedded.ctx);
  ASSERT_EQ(installed->effect, embedded.effect);
  ASSERT_EQ(installed->retain, embedded.retain);
  ASSERT_EQ(installed->release, embedded.release);

  er_scheduler_free(sys);
  pl_store_free(store);
}
