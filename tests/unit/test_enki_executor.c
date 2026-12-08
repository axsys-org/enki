#include "test.h"

#include "enki/actor.h"
#include "plan/eval.h"
#include "plan/heap.h"
#include "plan/store.h"

#include "../../pkg/enki/src/actor_internal.h"

TEST(actor_executor, attaches_runs_and_detaches) {
  pl_store* store = pl_store_new_mem();
  er_scheduler* sys = er_scheduler_new(store, (er_config){0});

  ASSERT_NULL(sys->mt);
  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 1});
  ASSERT_EQ(sys->mt, ex);
  ASSERT_EQ(er_mt_executor_run(ex), ER_RUN_IDLE);
  ASSERT_EQ(sys->mt, ex);

  er_mt_executor_free(ex);
  ASSERT_NULL(sys->mt);
  er_scheduler_free(sys);
  pl_store_free(store);
}

TEST(actor_executor, drives_owned_adopted_root) {
  pl_store* store = pl_store_new_mem();
  pl_heap* heap = pl_heap_new(1 << 12, store);
  pl_thread* thread = pl_thread_new(heap);
  er_scheduler* sys = er_scheduler_new(store, (er_config){0});
  er_actor* root = er_scheduler_adopt(sys, thread);
  er_mt_executor* ex = er_mt_executor_new(sys, (er_mt_config){.workers = 1});

  pl_thread_start(thread, 42);
  ASSERT_EQ(er_mt_executor_drive(ex, root), ER_DRIVE_DONE);
  ASSERT_EQ(pl_thread_result(thread), 42);

  er_mt_executor_free(ex);
  er_scheduler_free(sys);
  pl_thread_free(thread);
  pl_heap_free(heap);
  pl_store_free(store);
}
