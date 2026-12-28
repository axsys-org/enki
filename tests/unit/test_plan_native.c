/* Child modes use exec, not inherited mappings, to test genuine reopen. */
int native_test_main(int argc, char** argv);
#define main native_test_main
#include "test.h"
#undef main
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#include "test_plan.h"
#include "plan/plangrm.h"
#include "../../pkg/plan/src/store_internal.h"
#include "axsys/ds.h"
#include "axsys/sha256.h"

extern char** environ;
static char native_binary[PATH_MAX];
static char native_dir[128];
static test_rt rt;

static void native_setup(void) {
  snprintf(native_dir, sizeof(native_dir), "/tmp/enki-native-XXXXXX");
  ASSERT_NOT_NULL(mkdtemp(native_dir));
  char err[256];
  rt.store = pl_store_new_native(native_dir, err, sizeof(err));
  ASSERT_NOT_NULL(rt.store, "%s", err);
  rt.heap = pl_heap_new(1 << 16, rt.store);
  rt.t = pl_thread_new(rt.heap);
}
static void native_teardown(void) {
  if (rt.store != NULL)
    test_rt_free(&rt);
  rt = (test_rt){0};
  const char* files[] = {"arena.dat", "arena.writer.lock", "arena.commit.lock"};
  for (size_t i = 0; i < sizeof(files) / sizeof(*files); i++) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", native_dir, files[i]);
    (void)unlink(path);
  }
  (void)rmdir(native_dir);
}
TEST_FIXTURE(native, native_setup, native_teardown)

static void close_rt(void) {
  test_rt_free(&rt);
  rt = (test_rt){0};
}
static void reopen_rt(void) {
  char err[256];
  rt.store = pl_store_new_native(native_dir, err, sizeof(err));
  ASSERT_NOT_NULL(rt.store, "%s", err);
  rt.heap = pl_heap_new(1 << 16, rt.store);
  rt.t = pl_thread_new(rt.heap);
}
static pl_val save_nat(uint64_t value, uint8_t hash[32], bool root) {
  size_t slot = rt.t->vsp;
  pl_vpush(rt.t, pl_pin(rt.t, value));
  char err[256];
  bool ok = root ? pl_store_save_root(rt.store, rt.t->vstack[slot], hash, err,
                                      sizeof(err))
                 : pl_store_save_pin(rt.store, rt.t->vstack[slot], hash, err,
                                     sizeof(err));
  ASSERT(ok, "%s", err);
  pl_val pin = pl_make(PL_TAG_PIN, pl_pin_resolved(pl_ptr(rt.t->vstack[slot])));
  rt.t->vsp = slot;
  return pin;
}
TEST(native, bundle_import_validates_before_committing) {
  char err[256];
  uint8_t hash[32], actual[32], *bytes;
  size_t len;
  pl_val leaf = save_nat(42, hash, false);
  pl_val args[] = {leaf, leaf};
  pl_val root = pl_pin(rt.t, test_app(rt.t, 0, 2, args));
  ASSERT(pl_store_save_pin(rt.store, root, hash, err, sizeof(err)));
  ASSERT(pl_store_bundle_encode(root, &bytes, &len, err, sizeof(err)));
  close_rt();
  reopen_rt();
  hash[0] ^= 1;
  ASSERT(!pl_store_import_bundle(rt.store, bytes, len, hash, err, sizeof(err)));
  ASSERT(!pl_store_get_root(rt.store, actual));
  close_rt();
  reopen_rt();
  hash[0] ^= 1;
  ASSERT(pl_store_import_bundle(rt.store, bytes, len, hash, err, sizeof(err)),
         "%s", err);
  ASSERT(!pl_store_import_bundle(rt.store, bytes, len, hash, err, sizeof(err)));
  free(bytes);
  close_rt();
  reopen_rt();
  ASSERT(pl_store_get_root(rt.store, actual));
  ASSERT_EQ(memcmp(hash, actual, 32), 0);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
}

static int child(const char* mode, const char* a, const char* b) {
  char* args[] = {native_binary, "--native-child",    (char*)mode,
                  native_dir,    (char*)(a ? a : ""), (char*)(b ? b : ""),
                  NULL};
  pid_t pid;
  ASSERT_EQ(posix_spawn(&pid, native_binary, NULL, NULL, args, environ), 0);
  int status;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  ASSERT(WIFEXITED(status), "child %s status %d", mode, status);
  return WEXITSTATUS(status);
}
static bool fault_return(void* ctx, const char* point) {
  return strcmp(ctx, point) != 0;
}
static void remove_silo(const char* dir) {
  const char* files[] = {"data.mdb", "lock.mdb", "pins.pack"};
  for (size_t i = 0; i < sizeof(files) / sizeof(*files); ++i) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, files[i]);
    (void)unlink(path);
  }
  (void)rmdir(dir);
}

TEST(native, durable_root_survives_failed_save_and_cache_loss) {
  char dir[] = "/tmp/enki-silo-XXXXXX", err[256], path[256];
  ASSERT_NOT_NULL(mkdtemp(dir));
  pl_store* silo = pl_store_new_silo(dir, 1 << 24);
  ASSERT_NOT_NULL(silo);
  uint8_t initial[32], committed[32], actual[32];
  save_nat(41, initial, true);
  ASSERT(pl_store_bind_silo(rt.store, silo, true, err, sizeof(err)), "%s", err);
  save_nat(42, committed, true);
  ASSERT(pl_store_get_root(silo, actual));
  ASSERT_EQ(memcmp(actual, committed, 32), 0);
  pl_native_set_fault(rt.store, fault_return, "before_silo_commit");
  ASSERT(!pl_store_save_root(rt.store, pl_pin(rt.t, 43), actual, err,
                             sizeof(err)));
  close_rt();
  for (int i = 0; i < 2; ++i) {
    if (i) {
      snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
      ASSERT_EQ(unlink(path), 0);
    }
    reopen_rt();
    silo = pl_store_new_silo(dir, 1 << 24);
    ASSERT_NOT_NULL(silo);
    ASSERT(pl_store_bind_silo(rt.store, silo, false, err, sizeof(err)), "%s",
           err);
    ASSERT(pl_store_get_root(rt.store, actual));
    ASSERT_EQ(memcmp(actual, committed, 32), 0);
    ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
    close_rt();
  }
  remove_silo(dir);
}

TEST(native, silo_sync_skips_local_subgraphs_and_rejects_corruption) {
  char src[] = "/tmp/enki-src-XXXXXX", dst[] = "/tmp/enki-dst-XXXXXX";
  char err[256], path[256];
  ASSERT_NOT_NULL(mkdtemp(src));
  ASSERT_NOT_NULL(mkdtemp(dst));
  pl_store* source = pl_store_new_silo(src, 1 << 24);
  pl_store* dest = pl_store_new_silo(dst, 1 << 24);
  ASSERT_NOT_NULL(source);
  ASSERT_NOT_NULL(dest);
  uint8_t leaf[32], root[32], bad[32], actual[32];
  pl_val pin = save_nat(12, leaf, true);
  ASSERT(pl_store_copy_root(rt.store, source, leaf, err, sizeof(err)));
  ASSERT(pl_store_copy_root(source, dest, leaf, err, sizeof(err)));
  pl_val args[] = {pin, pin};
  ASSERT(pl_store_save_root(rt.store, pl_pin(rt.t, test_app(rt.t, 0, 2, args)),
                            root, err, sizeof(err)));
  ASSERT(pl_store_copy_root(rt.store, source, root, err, sizeof(err)));
  save_nat(45, bad, true);
  ASSERT(pl_store_copy_root(rt.store, source, bad, err, sizeof(err)));
  // Only the new parent is readable at the source.
  snprintf(path, sizeof(path), "%s/pins.pack", src);
  int fd = open(path, O_RDWR);
  ASSERT(fd >= 0);
  ASSERT_EQ(pwrite(fd, "x", 1, 0), 1);
  off_t end = lseek(fd, 0, SEEK_END);
  ASSERT_EQ(pwrite(fd, "x", 1, end - 1), 1);
  close(fd);
  ASSERT(pl_store_copy_root(source, dest, root, err, sizeof(err)), "%s", err);
  ASSERT(pl_store_copy_root(source, dest, root, err, sizeof(err)));
  ASSERT(!pl_store_copy_root(source, dest, bad, err, sizeof(err)));
  ASSERT(pl_store_get_root(dest, actual));
  ASSERT_EQ(memcmp(root, actual, 32), 0);
  pl_store_free(source);
  pl_store_free(dest);
  remove_silo(src);
  remove_silo(dst);
}

static bool fault_crash(void* ctx, const char* point) {
  if (strcmp(ctx, point) == 0)
    _exit(77);
  return true;
}

#ifdef __linux__
TEST(native, code_slots_reserve_without_commit_or_population) {
  /* RSS alone cannot catch removal of MAP_NORESERVE: an ordinary anonymous
   * mapping is also demand-paged, but charges the entire table to commit.
   * Inspect this VMA rather than noisy, system-wide Committed_AS deltas. */
  FILE* policy = fopen("/proc/sys/vm/overcommit_memory", "r");
  ASSERT_NOT_NULL(policy);
  int overcommit = -1;
  int scanned = fscanf(policy, "%d", &overcommit);
  ASSERT_EQ(fclose(policy), 0);
  ASSERT_EQ(scanned, 1);
  /* Linux ignores MAP_NORESERVE in strict mode. This checks the reservation
   * flags without changing the host policy; it does not simulate mode 2. */
  if (overcommit == 2)
    SKIP_TEST("strict overcommit ignores MAP_NORESERVE");

  uintptr_t slots = (uintptr_t)pl_native_code_slots;
  ASSERT_NEQ(slots, 0);
  uint64_t bytes = (PL_NATIVE_BYTES / (PL_PIN_CELLS(0) * sizeof(pl_cell)) + 1) *
                   sizeof(pl_cell);
  FILE* smaps = fopen("/proc/self/smaps", "r");
  ASSERT_NOT_NULL(smaps);
  char line[1024];
  bool found = false, flags = false, noreserve = false, accounted = false;
  bool have_rss = false, have_swap = false;
  unsigned long rss = 0, swap = 0;
  while (fgets(line, sizeof(line), smaps) != NULL) {
    unsigned long long start, end;
    if (sscanf(line, "%llx-%llx", &start, &end) == 2) {
      if (found)
        break;
      if (slots < start || slots >= end)
        continue;
      found = true;
      ASSERT_GTE(end - slots, bytes);
    } else if (found) {
      if (sscanf(line, "Rss: %lu kB", &rss) == 1)
        have_rss = true;
      else if (sscanf(line, "Swap: %lu kB", &swap) == 1)
        have_swap = true;
      else if (strncmp(line, "VmFlags:", 8) == 0) {
        flags = true;
        for (char* flag = strtok(line + 8, " \t\n"); flag != NULL;
             flag = strtok(NULL, " \t\n")) {
          noreserve |= strcmp(flag, "nr") == 0;
          accounted |= strcmp(flag, "ac") == 0;
        }
      }
    }
  }
  ASSERT_FALSE(ferror(smaps));
  ASSERT_EQ(fclose(smaps), 0);
  ASSERT(found);
  ASSERT(flags);
  ASSERT(noreserve, "code-slot VMA must have VmFlags nr (MAP_NORESERVE)");
  ASSERT_FALSE(accounted, "code-slot VMA must not have VmFlags ac");
  ASSERT(have_rss && have_swap);
  /* Allow a little startup bookkeeping and page-size variation, but never
   * eager population of the multi-GiB table. Include swapped-out pages. */
  ASSERT_LTE(rss + swap, 1024);
}
#endif

TEST(native, exact_address_staging_and_reopen) {
  uint8_t hash[32], root[32];
  pl_val p = save_nat(42, hash, false);
  ASSERT_GTE(pl_addr(p), PL_NATIVE_BASE);
  ASSERT_LT(pl_addr(p), PL_NATIVE_BASE + PL_NATIVE_BYTES);
  ASSERT_FALSE(pl_store_get_root(rt.store, root));
  ASSERT_EQ(child("empty", NULL, NULL), 0);
  ASSERT_EQ(child("writer-blocked", NULL, NULL), 0);
  char err[256];
  ASSERT(pl_store_save_root(rt.store, p, root, err, sizeof(err)), "%s", err);
  ASSERT_MEM_EQ(root, hash, 32);
  char addr[64];
  snprintf(addr, sizeof(addr), "%llu", (unsigned long long)p);
  ASSERT_EQ(child("read", "42", addr), 0);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
  close_rt();
  reopen_rt();
  ASSERT_EQ(ax_arrlen(rt.store->pins), 0); /* no eager registration */
  ASSERT_EQ(ax_hmlen(rt.store->intern), 0);
  ASSERT_EQ(pl_store_load(rt.t, hash), p);
}
TEST(native, same_root_checkpoints_staging_and_close_discards_ice) {
  uint8_t a[32], b[32], c[32];
  pl_val root = save_nat(10, a, true);
  (void)save_nat(20, b, false);
  char err[256];
  ASSERT(pl_store_save_root(rt.store, root, NULL, err, sizeof(err)), "%s", err);
  ASSERT_EQ(pl_store_root_log_head(rt.store), 1);
  (void)save_nat(30, c, false);
  close_rt();
  reopen_rt();
  pl_val found;
  ASSERT(pl_native_load(rt.store, b, &found, err, sizeof(err)), "%s", err);
  ASSERT_FALSE(pl_native_load(rt.store, c, &found, err, sizeof(err)));
  ASSERT_EQ(pl_pin_body(pl_ptr(found)), 20);
}
TEST(native, nested_graph_sharing_hash_and_code_slots) {
  uint8_t child_hash[32];
  pl_val leaf = save_nat(73, child_hash, false);
  pl_vpush(rt.t, leaf);
  pl_vpush(rt.t, test_app1(rt.t, 0, 99));
  pl_val fields[3] = {rt.t->vstack[0], rt.t->vstack[1], rt.t->vstack[1]};
  pl_vpush(rt.t, test_app(rt.t, 0, 3, fields));
  pl_nf(rt.t, rt.t->vstack[2]);
  uint8_t expected[32], actual[32];
  char err[256];
  ASSERT(pl_silo_hash(rt.t->vstack[2], &rt.t->vstack[0], 1, expected, err,
                      sizeof(err)),
         "%s", err);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[2]));
  ASSERT(
      pl_store_save_root(rt.store, rt.t->vstack[3], actual, err, sizeof(err)),
      "%s", err);
  ASSERT_MEM_EQ(expected, actual, 32);
  pl_val root = pl_store_load(rt.t, actual);
  pl_cell* app = pl_ptr(pl_pin_body(pl_ptr(root)));
  ASSERT_EQ(pl_app_args(app)[1], pl_app_args(app)[2]);
  ASSERT_EQ(pl_app_args(app)[0], leaf);
  pl_code dummy = {0};
  uint64_t id = pl_ptr(root)[6];
  pl_pin_set_code(pl_ptr(root), &dummy);
  ASSERT_EQ(pl_pin_code(pl_ptr(root)), &dummy);
  ASSERT_EQ(pl_ptr(root)[6], id);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
  close_rt();
  reopen_rt();
  ASSERT_EQ(pl_store_load(rt.t, actual), root);
  ASSERT_NULL(pl_pin_code(pl_ptr(root)));
}
TEST(native, readonly_rejects_mutations) {
  uint8_t hash[32];
  (void)save_nat(5, hash, true);
  close_rt();
  char err[256];
  rt.store = pl_store_new_native_ro(native_dir, err, sizeof(err));
  ASSERT_NOT_NULL(rt.store, "%s", err);
  rt.heap = pl_heap_new(1 << 16, rt.store);
  rt.t = pl_thread_new(rt.heap);
  pl_val pin = pl_store_load(rt.t, hash);
  ASSERT_FALSE(pl_store_save_root(rt.store, pin, NULL, err, sizeof(err)));
  ASSERT_FALSE(pl_store_save_pin(rt.store, pin, NULL, err, sizeof(err)));
  ASSERT_FALSE(pl_store_backend_put(rt.store, hash, hash, 32));
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
}
TEST(native, publication_failures_are_retryable_or_poisoned) {
  uint8_t old[32], hash[32];
  (void)save_nat(42, old, true);
  pl_vpush(rt.t, pl_pin(rt.t, 43));
  char err[256];
  pl_native_set_fault(rt.store, fault_return, "after_data_sync");
  ASSERT_FALSE(
      pl_store_save_root(rt.store, rt.t->vstack[0], hash, err, sizeof(err)));
  ASSERT_FALSE(pl_pin_is_hashed(rt.t->vstack[0]));
  ASSERT(pl_store_get_root(rt.store, hash));
  ASSERT_MEM_EQ(hash, old, 32);
  pl_native_set_fault(rt.store, NULL, NULL);
  ASSERT(pl_store_save_root(rt.store, rt.t->vstack[0], hash, err, sizeof(err)),
         "%s", err);
  pl_vpush(rt.t, pl_pin(rt.t, 44));
  pl_native_set_fault(rt.store, fault_return, "after_superblock");
  ASSERT_FALSE(
      pl_store_save_root(rt.store, rt.t->vstack[1], NULL, err, sizeof(err)));
  pl_native_set_fault(rt.store, NULL, NULL);
  ASSERT_FALSE(
      pl_store_save_root(rt.store, rt.t->vstack[1], NULL, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "reopen"));
  close_rt();
  reopen_rt();
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
}
TEST(native, crash_boundaries) {
  const char* points[] = {"grow",
                          "object",
                          "index",
                          "before_data_sync",
                          "after_data_sync",
                          "before_superblock",
                          "after_superblock",
                          "after_superblock_sync"};
  for (size_t i = 0; i < sizeof(points) / sizeof(*points); i++) {
    uint8_t hash[32];
    (void)save_nat(42, hash, true);
    close_rt();
    ASSERT_EQ(child("crash", points[i], NULL), 77);
    reopen_rt();
    ASSERT(pl_store_get_root(rt.store, hash));
    pl_val pin = pl_store_load(rt.t, hash);
    pl_val value = pl_pin_body(pl_ptr(pin));
    ASSERT(value == 42 || value == 43);
    if (i < 6)
      ASSERT_EQ(value, 42);
    if (i == 7)
      ASSERT_EQ(value, 43);
    char err[256];
    ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
    /* Make the next crash attempt allocate a genuinely new object. */
    close_rt();
    char path[256];
    snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
    ASSERT_EQ(unlink(path), 0);
    reopen_rt();
  }
}
TEST(native, history_and_pat_routing) {
  uint8_t hashes[80][32];
  for (uint64_t i = 0; i < 80; i++)
    (void)save_nat(i, hashes[i], true);
  pl_store_root_entry entries[7];
  ASSERT_EQ(pl_store_root_log(rt.store, 13, entries, 7), 7);
  for (size_t i = 0; i < 7; i++) {
    ASSERT_EQ(entries[i].seq, 13 + i);
    ASSERT_MEM_EQ(entries[i].hash, hashes[12 + i], 32);
  }
  close_rt();
  reopen_rt();
  for (uint64_t i = 0; i < 80; i++)
    ASSERT_EQ(pl_pin_body(pl_ptr(pl_store_load(rt.t, hashes[i]))), i);
  char err[256];
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
  pl_store_usage u;
  ASSERT(pl_store_get_usage(rt.store, &u, err, sizeof(err)), "%s", err);
  ASSERT_EQ(u.committed_bytes, u.object_bytes + u.index_bytes +
                                   u.journal_bytes + u.overhead_bytes);
  ASSERT_GT(u.object_bytes, 0);
  ASSERT_GT(u.index_bytes, 0);
  ASSERT_GT(u.journal_bytes, 0);
}
TEST(native, single_store_and_transient_snapshot) {
  char err[256];
  ASSERT_NULL(pl_store_new_native(native_dir, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "one native"));
  pl_store* mem = pl_store_new_mem();
  ASSERT_NOT_NULL(mem);
  pl_store_free(mem);
  pl_vpush(rt.t, test_app1(rt.t, 0, 7));
  pl_nf(rt.t, rt.t->vstack[0]);
  pl_val snapshot = pl_store_snapshot_normal(rt.t, rt.t->vstack[0]);
  ASSERT(pl_store_owns(rt.store, snapshot));
  ASSERT(pl_addr(snapshot) < PL_NATIVE_BASE ||
         pl_addr(snapshot) >= PL_NATIVE_BASE + PL_NATIVE_BYTES);
  uint8_t hash[32];
  ASSERT_FALSE(pl_store_get_root(rt.store, hash));
}
TEST(native, reject_legacy_and_invalid_existing_file) {
  close_rt();
  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  ASSERT_EQ(unlink(path), 0);
  char old[256];
  snprintf(old, sizeof(old), "%s/pins.pack", native_dir);
  int fd = open(old, O_WRONLY | O_CREAT, 0600);
  ASSERT_GTE(fd, 0);
  close(fd);
  char err[256];
  ASSERT_NULL(pl_store_new_native(native_dir, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "fresh directory"));
  ASSERT_EQ(unlink(old), 0);
  fd = open(path, O_WRONLY | O_CREAT, 0600);
  ASSERT_GTE(fd, 0);
  close(fd);
  ASSERT_NULL(pl_store_new_native(native_dir, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "no valid"));
}
TEST(native, torn_superblock_falls_back) {
  uint8_t hash[32];
  (void)save_nat(42, hash, true);
  (void)save_nat(43, hash, true);
  close_rt();
  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  int fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  uint8_t bad = 0xff;
  ASSERT_EQ(pwrite(fd, &bad, 1, 0), 1);
  close(fd);
  reopen_rt();
  ASSERT(pl_store_get_root(rt.store, hash));
  ASSERT_EQ(pl_pin_body(pl_ptr(pl_store_load(rt.t, hash))), 42);
}

TEST(native, collision_never_overwrites_existing_mapping) {
  close_rt();
  void* wanted = (void*)(uintptr_t)(PL_NATIVE_BASE + PL_NATIVE_GRANULE * 9);
#ifdef __APPLE__
  mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)wanted;
  ASSERT_EQ(mach_vm_allocate(mach_task_self(), &addr, PL_NATIVE_GRANULE,
                             VM_FLAGS_FIXED),
            KERN_SUCCESS);
  void* p = (void*)(uintptr_t)addr;
#else
  void* p = mmap(wanted, PL_NATIVE_GRANULE, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
  ASSERT_EQ(p, wanted);
  *(volatile uint64_t*)p = UINT64_C(0x12345678abcdef);
  char err[256];
  ASSERT_NULL(pl_store_new_native(native_dir, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "unavailable"));
  ASSERT_EQ(*(volatile uint64_t*)p, UINT64_C(0x12345678abcdef));
  /* A non-native allocator may occupy this range while no native store is
   * open. Address alone must not turn its inline code field into an ID. */
  pl_cell* ordinary = p;
  ordinary[0] =
      pl_hdr_make(PL_K_PIN, PL_F_NORMAL | PL_F_PIN_HASHED, 0, PL_PIN_CELLS(0));
  ordinary[6] = 0;
  pl_code code = {0};
  pl_pin_set_code(ordinary, &code);
  ASSERT_EQ(pl_pin_code_raw(ordinary), &code);
  ASSERT_EQ(pl_pin_code_slot(ordinary), ordinary + 6);
  ASSERT_EQ(munmap(p, PL_NATIVE_GRANULE), 0);
  reopen_rt();
}
TEST(native, large_extent_stream_import_and_cache_mapping) {
  size_t bytes = 3 * PL_NATIVE_GRANULE + 19;
  uint8_t* data = malloc(bytes);
  ASSERT_NOT_NULL(data);
  memset(data, 0xa7, bytes);
  pl_vpush(rt.t, pl_nat_from_bytes(rt.t, data, bytes));
  free(data);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[0]));
  char err[256];
  uint8_t hash[32];
  ASSERT(pl_store_save_root(rt.store, rt.t->vstack[1], hash, err, sizeof(err)),
         "%s", err);
  pl_val pin = pl_store_load(rt.t, hash);
  ASSERT_EQ((pl_addr(pin) - 48) % PL_NATIVE_GRANULE, 0);
  uint8_t* stream = NULL;
  size_t stream_len = 0;
  ASSERT(pl_silo_encode_buffer(pl_pin_body(pl_ptr(pin)), NULL, 0, NULL, NULL,
                               &stream, &stream_len, hash, err, sizeof(err)),
         "%s", err);
  pl_val duplicate;
  ASSERT(pl_store_load_silo_stream(rt.t, rt.store, stream, stream_len,
                                   &duplicate, err, sizeof(err)),
         "%s", err);
  ASSERT_EQ(duplicate, pin);
  uint8_t key[32] = {5};
  ASSERT(pl_store_backend_put(rt.store, key, hash, 32));
  ASSERT(pl_store_save_root(rt.store, pin, NULL, err, sizeof(err)), "%s", err);
  struct stat st;
  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  ASSERT_EQ(stat(path, &st), 0);
  ASSERT_LT((uint64_t)st.st_size, 16 * PL_NATIVE_GRANULE);
  close_rt();
  reopen_rt();
  uint8_t* cached;
  size_t len;
  ASSERT(pl_store_backend_get(rt.store, key, &cached, &len));
  ASSERT_EQ(len, 32);
  ASSERT_MEM_EQ(cached, hash, 32);
  free(cached);
  ASSERT_EQ(pl_store_load(rt.t, hash), pin);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
  close_rt();
  ASSERT_EQ(unlink(path), 0);
  reopen_rt();
  ASSERT(pl_store_load_silo_stream(rt.t, rt.store, stream, stream_len,
                                   &duplicate, err, sizeof(err)),
         "%s", err);
  ax_arrfree(stream);
  ASSERT_GTE(pl_addr(duplicate), PL_NATIVE_BASE);
  ASSERT_MEM_EQ(pl_pin_hash(duplicate), hash, 32);
  ASSERT(pl_store_save_root(rt.store, duplicate, NULL, err, sizeof(err)), "%s",
         err);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
}

typedef struct native_demand {
  pl_store* s;
  pl_val pin;
  void* result;
} native_demand;
static void* demand_worker(void* ctx) {
  native_demand* w = ctx;
  w->result = pl_store_code_demand(w->s, w->pin);
  return NULL;
}
TEST(native, default_p6_reopen_cache_namespace_and_literal_lifetime) {
  ASSERT(rt.store->compiler_native);
  ASSERT_NULL(rt.store->compiler_t);
  pl_vpush(rt.t, test_app1(rt.t, 99, 42));
  pl_vpush(rt.t, test_app1(rt.t, 0, rt.t->vstack[0]));
  pl_vpush(rt.t, test_law(rt.t, 1, 7, rt.t->vstack[1]));
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[2]));
  uint8_t hash[32], pre[68], key[32], rowhash[32];
  char error[256];
  ASSERT(
      pl_store_save_root(rt.store, rt.t->vstack[3], hash, error, sizeof error));
  pl_val law = pl_store_load(rt.t, hash);
  pl_val result = pl_apply(rt.t, law, 0);
  ASSERT_EQ(pl_app_args(pl_ptr(result))[0], 42);
  ASSERT(pl_store_owns(rt.store, result));
  pl_code* code = pl_pin_code(pl_ptr(law));
  ASSERT_NOT_NULL(code);
  pl_val words[] = {OP_PUSH_LIT, result, OP_RET};
  pl_vpush(rt.t, test_app(rt.t, 0, 3, words));
  pl_nf(rt.t, rt.t->vstack[4]);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[4]));
  ASSERT(pl_store_save_pin(rt.store, rt.t->vstack[5], rowhash, error,
                           sizeof error));
  memcpy(pre, "plgn", 4);
  memcpy(pre + 4, pl_plangrm_p6_identity(), 32);
  memcpy(pre + 36, hash, 32);
  ax_sha256(pre, sizeof pre, key);
  ASSERT(pl_store_backend_put(rt.store, key, rowhash, 32));
  /* Retired code literals survive destruction of the compiler's GC1 heap. */
  ASSERT(pl_store_disable_compiler(rt.store));
  ASSERT_EQ(pl_app_args(pl_ptr(result))[0], 42);
  ASSERT_EQ(rt.store->codes[0], code);
  ASSERT(pl_store_save_root(rt.store, law, NULL, error, sizeof error));
  close_rt();
  reopen_rt();
  ASSERT(rt.store->compiler_native);
  ASSERT_NULL(rt.store->compiler_t);
  law = pl_store_load(rt.t, hash);
  ASSERT_NULL(pl_pin_code(pl_ptr(law)));
  result = pl_apply(rt.t, law, 0);
  ASSERT_EQ(pl_app_args(pl_ptr(result))[0], 42);
  ASSERT_NOT_NULL(pl_pin_code(pl_ptr(law)));
  /* A native cache hit needs no scratch/result allocations on GC1. */
  ASSERT_EQ(rt.store->compiler_h->free, rt.store->compiler_h->from);
  /* The same 32-byte identity in the PLAN namespace must miss. */
  ASSERT(pl_store_put_compiler(rt.store, pl_plangrm_p6_identity()));
  ASSERT_NULL(pl_store_code_demand(rt.store, law));
  ASSERT(pl_store_use_native_compiler(rt.store));
  ASSERT_NOT_NULL(pl_store_code_demand(rt.store, law));
  ASSERT(pl_store_verify(rt.store, error, sizeof error), "%s", error);
}

TEST(native, lazy_law_registration_concurrent_demand_and_invalidation) {
  pl_vpush(rt.t, test_law(rt.t, 1, 7, 1));
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[0]));
  uint8_t hash[32];
  char err[256];
  ASSERT(pl_store_save_root(rt.store, rt.t->vstack[1], hash, err, sizeof(err)),
         "%s", err);
  pl_val pin = pl_store_load(rt.t, hash);
  ASSERT_EQ(pl_apply(rt.t, pin, 123), 123);
  uint8_t compiler[32] = {1, 2}, rowhash[32], pre[68], key[32];
  pl_val ops[] = {OP_PUSH_VAR, 1, OP_RET};
  pl_vpush(rt.t, test_app(rt.t, 0, 3, ops));
  pl_nf(rt.t, rt.t->vstack[2]);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[2]));
  ASSERT(
      pl_store_save_pin(rt.store, rt.t->vstack[3], rowhash, err, sizeof(err)),
      "%s", err);
  memcpy(pre, "plgc", 4);
  memcpy(pre + 4, compiler, 32);
  memcpy(pre + 36, hash, 32);
  ax_sha256(pre, sizeof(pre), key);
  ASSERT(pl_store_backend_put(rt.store, key, rowhash, 32));
  ASSERT(pl_store_save_root(rt.store, pin, NULL, err, sizeof(err)), "%s", err);
  close_rt();
  reopen_rt();
  ASSERT_EQ(ax_arrlen(rt.store->pins), 0);
  ASSERT(pl_store_put_compiler(rt.store, compiler));
  ASSERT_NULL(pl_pin_code_raw(pl_ptr(pin)));
  uint64_t id = pl_ptr(pin)[6];
  native_demand workers[8];
  pthread_t threads[8];
  for (size_t i = 0; i < 8; i++) {
    workers[i] = (native_demand){.s = rt.store, .pin = pin};
    ASSERT_EQ(pthread_create(&threads[i], NULL, demand_worker, &workers[i]), 0);
  }
  for (size_t i = 0; i < 8; i++) {
    ASSERT_EQ(pthread_join(threads[i], NULL), 0);
  }
  pl_code* code = pl_pin_code(pl_ptr(pin));
  ASSERT_NOT_NULL(code);
  for (size_t i = 0; i < 8; i++)
    ASSERT(workers[i].result == NULL || workers[i].result == code);
  ASSERT_EQ(ax_arrlen(rt.store->codes), 1);
  ASSERT_EQ(pl_apply(rt.t, pin, 234), 234);
  ASSERT_EQ(pl_ptr(pin)[6], id);
  ASSERT_EQ(ax_arrlen(rt.store->pins), 2);
  memset(compiler, 0xff, 32);
  ASSERT(pl_store_put_compiler(rt.store, compiler));
  ASSERT_NULL(pl_pin_code(pl_ptr(pin)));
  ASSERT_EQ(rt.store->codes[0], code); /* suspended frames retain old code */
  ASSERT_EQ(pl_apply(rt.t, pin, 456), 456);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
}

TEST(native, global_cache_export_import_and_local_checkpoint) {
  char cache[256];
  snprintf(cache, sizeof(cache), "%s/cache", native_dir);
  ASSERT_EQ(mkdir(cache, 0700), 0);
  char* saved_dir =
      getenv("PL_CODECACHE_DIR") ? strdup(getenv("PL_CODECACHE_DIR")) : NULL;
  char* saved_flag =
      getenv("PL_CODECACHE") ? strdup(getenv("PL_CODECACHE")) : NULL;
  setenv("PL_CODECACHE_DIR", cache, 1);
  unsetenv("PL_CODECACHE");
  pl_codecache_reset();
  pl_val ops[3] = {OP_PUSH_VAR, 1, OP_RET};
  pl_vpush(rt.t, test_app(rt.t, 0, 3, ops));
  pl_nf(rt.t, rt.t->vstack[0]);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[0]));
  uint8_t rowhash[32], lawhash[32], compiler[32] = {1, 2};
  char err[256];
  ASSERT(
      pl_store_save_pin(rt.store, rt.t->vstack[1], rowhash, err, sizeof(err)),
      "%s", err);
  pl_vpush(rt.t, test_law(rt.t, 1, 7, 1));
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[2]));
  ASSERT(
      pl_store_save_root(rt.store, rt.t->vstack[3], lawhash, err, sizeof(err)),
      "%s", err);
  uint8_t pre[68], key[32];
  memcpy(pre, "plgc", 4);
  memcpy(pre + 4, compiler, 32);
  memcpy(pre + 36, lawhash, 32);
  ax_sha256(pre, sizeof(pre), key);
  ASSERT(pl_store_backend_put(rt.store, key, rowhash, 32));
  ASSERT(pl_store_put_compiler(rt.store, compiler));
  ASSERT_NOT_NULL(pl_store_code_demand(rt.store, rt.t->vstack[3]));
  ASSERT_EQ(pl_apply(rt.t, rt.t->vstack[3], 321), 321);
  ASSERT(pl_store_save_root(rt.store, rt.t->vstack[3], NULL, err, sizeof(err)),
         "%s", err);
  close_rt();
  pl_codecache_reset();
  uint8_t* encoded;
  size_t len;
  ASSERT(pl_codecache_get(key, &encoded, &len));
  ASSERT_GT(len, 0);
  free(encoded);
  char arena[256];
  snprintf(arena, sizeof(arena), "%s/arena.dat", native_dir);
  ASSERT_EQ(unlink(arena), 0);
  reopen_rt();
  pl_vpush(rt.t, test_law(rt.t, 1, 7, 1));
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[0]));
  ASSERT(pl_store_save_root(rt.store, rt.t->vstack[1], NULL, err, sizeof(err)),
         "%s", err);
  ASSERT_FALSE(pl_store_backend_get(rt.store, key, &encoded, &len));
  ASSERT(pl_store_put_compiler(rt.store, compiler));
  /* Compiler hash is deliberately absent: only the global Silo row can supply
   * code. */
  ASSERT_NOT_NULL(pl_store_code_demand(rt.store, rt.t->vstack[1]));
  ASSERT_EQ(pl_apply(rt.t, rt.t->vstack[1], 654), 654);
  pl_val row;
  ASSERT(pl_native_load(rt.store, rowhash, &row, err, sizeof(err)), "%s", err);
  ASSERT_GTE(pl_addr(row), PL_NATIVE_BASE);
  ASSERT(pl_store_save_root(rt.store, rt.t->vstack[1], NULL, err, sizeof(err)),
         "%s", err);
  close_rt();
  pl_codecache_reset();
  setenv("PL_CODECACHE", "0", 1);
  reopen_rt();
  pl_val law = pl_store_load(rt.t, lawhash);
  ASSERT(pl_store_put_compiler(rt.store, compiler));
  ASSERT_NOT_NULL(pl_store_code_demand(rt.store, law));
  ASSERT_EQ(pl_apply(rt.t, law, 987), 987);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
  pl_codecache_reset();
  if (saved_dir) {
    setenv("PL_CODECACHE_DIR", saved_dir, 1);
    free(saved_dir);
  } else
    unsetenv("PL_CODECACHE_DIR");
  if (saved_flag) {
    setenv("PL_CODECACHE", saved_flag, 1);
    free(saved_flag);
  } else
    unsetenv("PL_CODECACHE");
  const char* files[] = {"plgc.mdb", "lock.mdb", "plgc.lock"};
  for (size_t i = 0; i < 3; i++) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", cache, files[i]);
    (void)unlink(path);
  }
  (void)rmdir(cache);
}

/* Offset assertions deliberately encode the v1 disk ABI. Mutations below
 * recompute checksums so validation must inspect the contents too. */
static void rewrite_super(int fd, unsigned slot, size_t field, uint64_t value) {
  uint8_t sb[192];
  off_t at = (off_t)(slot * PL_NATIVE_GRANULE);
  ASSERT_EQ(pread(fd, sb, sizeof(sb), at), sizeof(sb));
  memcpy(sb + field, &value, 8);
  ax_sha256(sb + 32, sizeof(sb) - 32, sb);
  ASSERT_EQ(pwrite(fd, sb, sizeof(sb), at), sizeof(sb));
}
TEST(native, incompatible_profile_and_capacity_rejection) {
  close_rt();
  char path[256], err[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  int fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  rewrite_super(fd, 0, 72, PL_NATIVE_BASE + PL_NATIVE_GRANULE);
  ASSERT_NULL(pl_store_new_native(native_dir, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "incompatible"));
  rewrite_super(fd, 0, 72, PL_NATIVE_BASE);
  /* A valid empty sparse image at its capacity has no allocation room. */
  ASSERT_EQ(ftruncate(fd, (off_t)PL_NATIVE_BYTES), 0);
  rewrite_super(fd, 0, 96, PL_NATIVE_BYTES);
  close(fd);
  reopen_rt();
  pl_vpush(rt.t, pl_pin(rt.t, 42));
  ASSERT_FALSE(
      pl_store_save_pin(rt.store, rt.t->vstack[0], NULL, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "capacity"));
  ASSERT_FALSE(pl_pin_is_hashed(rt.t->vstack[0]));
}
TEST(native, verifier_detects_damaged_dependency_and_truncation_recovers) {
  uint8_t child_hash[32], root_hash[32];
  pl_val leaf = save_nat(77, child_hash, false);
  pl_vpush(rt.t, pl_pin(rt.t, leaf));
  char err[256];
  ASSERT(pl_store_save_root(rt.store, rt.t->vstack[0], root_hash, err,
                            sizeof(err)),
         "%s", err);
  close_rt();
  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  int fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  uint8_t byte;
  off_t at = (off_t)(pl_addr(leaf) - PL_NATIVE_BASE + 40);
  ASSERT_EQ(pread(fd, &byte, 1, at), 1);
  byte ^= 1;
  ASSERT_EQ(pwrite(fd, &byte, 1, at), 1);
  close(fd);
  reopen_rt(); /* normal startup does not traverse dependencies */
  ASSERT_FALSE(pl_store_verify(rt.store, err, sizeof(err)));
  close_rt();
  fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  ASSERT_EQ(ftruncate(fd, (off_t)(2 * PL_NATIVE_GRANULE)), 0);
  close(fd);
  reopen_rt();
  ASSERT_FALSE(pl_store_get_root(rt.store, root_hash));
}
TEST(native, live_inspector_refreshes_without_observing_ice) {
  uint8_t hash[32];
  (void)save_nat(42, hash, true);
  int to_child[2], from_child[2];
  ASSERT_EQ(pipe(to_child), 0);
  ASSERT_EQ(pipe(from_child), 0);
  posix_spawn_file_actions_t actions;
  ASSERT_EQ(posix_spawn_file_actions_init(&actions), 0);
  ASSERT_EQ(
      posix_spawn_file_actions_adddup2(&actions, to_child[0], STDIN_FILENO), 0);
  ASSERT_EQ(
      posix_spawn_file_actions_adddup2(&actions, from_child[1], STDOUT_FILENO),
      0);
  char* args[] = {native_binary, "--native-child", "live", native_dir, "", "",
                  NULL};
  ASSERT_EQ(posix_spawn_file_actions_addclose(&actions, to_child[0]), 0);
  ASSERT_EQ(posix_spawn_file_actions_addclose(&actions, to_child[1]), 0);
  ASSERT_EQ(posix_spawn_file_actions_addclose(&actions, from_child[0]), 0);
  ASSERT_EQ(posix_spawn_file_actions_addclose(&actions, from_child[1]), 0);
  pid_t pid;
  ASSERT_EQ(posix_spawn(&pid, native_binary, &actions, NULL, args, environ), 0);
  posix_spawn_file_actions_destroy(&actions);
  close(to_child[0]);
  close(from_child[1]);
  uint64_t value;
  ASSERT_EQ(read(from_child[0], &value, 8), 8);
  ASSERT_EQ(value, 42);
  pl_val next = save_nat(43, hash, false);
  ASSERT_EQ(write(to_child[1], "x", 1), 1);
  ASSERT_EQ(read(from_child[0], &value, 8), 8);
  ASSERT_EQ(value, 42);
  char err[256];
  ASSERT(pl_store_save_root(rt.store, next, NULL, err, sizeof(err)), "%s", err);
  ASSERT_EQ(write(to_child[1], "x", 1), 1);
  ASSERT_EQ(read(from_child[0], &value, 8), 8);
  ASSERT_EQ(value, 43);
  close(to_child[1]);
  close(from_child[0]);
  int status;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  ASSERT_EQ(status, 0);
}

static void readonly_fault(int signum) {
  _exit(128 + signum);
}
TEST(native, published_pages_are_readonly) {
  uint8_t hash[32];
  (void)save_nat(42, hash, true);
  int result = child("write", NULL, NULL);
  ASSERT(result == 128 + SIGBUS || result == 128 + SIGSEGV);
  ASSERT_EQ(pl_pin_body(pl_ptr(pl_store_load(rt.t, hash))), 42);
}
TEST(native, invalid_index_reference_is_not_a_checkpoint) {
  uint8_t hash[32];
  (void)save_nat(42, hash, true);
  close_rt();
  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  int fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  uint64_t index;
  ASSERT_EQ(pread(fd, &index, 8, (off_t)(PL_NATIVE_GRANULE + 104)), 8);
  uint8_t node[112];
  ASSERT_EQ(pread(fd, node, sizeof(node), (off_t)index), sizeof(node));
  uint64_t invalid = PL_NATIVE_BYTES;
  memcpy(node + 104, &invalid, 8);
  ax_sha256(node + 32, sizeof(node) - 32, node);
  ASSERT_EQ(pwrite(fd, node, sizeof(node), (off_t)index), sizeof(node));
  close(fd);
  reopen_rt();
  ASSERT_FALSE(pl_store_get_root(rt.store, hash));
}

TEST(native, verifier_checks_layout_and_edges_even_with_valid_checksum) {
  pl_vpush(rt.t, test_app1(rt.t, 0, 99));
  pl_nf(rt.t, rt.t->vstack[0]);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[0]));
  uint8_t hash[32];
  char err[256];
  ASSERT(pl_store_save_root(rt.store, rt.t->vstack[1], hash, err, sizeof(err)),
         "%s", err);
  pl_val pin = pl_store_load(rt.t, hash);
  uint64_t off = pl_addr(pin) - PL_NATIVE_BASE - 48;
  uint64_t app_offset =
      pl_addr(pl_pin_body(pl_ptr(pin))) - PL_NATIVE_BASE - off;
  close_rt();
  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  int fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  uint64_t len;
  ASSERT_EQ(pread(fd, &len, 8, (off_t)(off + 32)), 8);
  uint8_t* bytes = malloc((size_t)len);
  ASSERT_NOT_NULL(bytes);
  ASSERT_EQ(pread(fd, bytes, (size_t)len, (off_t)off), (ssize_t)len);
  pl_cell* header = (pl_cell*)(bytes + app_offset);
  *header = pl_hdr_set_meta(
      *header, 1); /* changes evaluation, but not the canonical hash */
  ax_sha256(bytes + 32, (size_t)len - 32, bytes);
  ASSERT_EQ(pwrite(fd, bytes, (size_t)len, (off_t)off), (ssize_t)len);
  close(fd);
  reopen_rt();
  ASSERT_FALSE(pl_store_verify(rt.store, err, sizeof(err)));
  close_rt();
  *header = pl_hdr_set_meta(*header, 0);
  pl_val invalid = pl_make(
      PL_TAG_APP, (void*)(uintptr_t)(PL_NATIVE_BASE + PL_NATIVE_BYTES - 8));
  memcpy(bytes + app_offset + 16, &invalid, 8);
  ax_sha256(bytes + 32, (size_t)len - 32, bytes);
  fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  ASSERT_EQ(pwrite(fd, bytes, (size_t)len, (off_t)off), (ssize_t)len);
  close(fd);
  free(bytes);
  reopen_rt();
  ASSERT_FALSE(pl_store_verify(rt.store, err, sizeof(err)));
}

/* Count the actual v1 records, including obsolete records and abandoned
 * staging. This catches write amplification that live-index accounting hides.
 */
static uint64_t index_records(void) {
  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  int fd = open(path, O_RDONLY);
  ASSERT_GTE(fd, 0);
  struct stat st;
  ASSERT_EQ(fstat(fd, &st), 0);
  uint64_t count = 0, at = 2 * PL_NATIVE_GRANULE;
  while (at < (uint64_t)st.st_size) {
    uint64_t boundary = (at / PL_NATIVE_GRANULE + 1) * PL_NATIVE_GRANULE;
    if (boundary - at < 48) {
      at = boundary;
      continue;
    }
    uint64_t header[6];
    ASSERT_EQ(pread(fd, header, sizeof(header), (off_t)at), sizeof(header));
    uint64_t len = header[4], type = header[5];
    if (len == 0) {
      at = boundary;
      continue;
    }
    ASSERT_GTE(len, 48);
    ASSERT_LTE(at + len, (uint64_t)st.st_size);
    if (type == 2) {
      ASSERT_EQ(len, 112);
      uint64_t fields[8];
      ASSERT_EQ(pread(fd, fields, sizeof(fields), (off_t)(at + 48)),
                sizeof(fields));
      if (fields[0] < 256) {
        /* Overlay handles are odd; only aligned disk offsets may escape. */
        ASSERT_EQ(fields[5] & 7, 0);
        ASSERT_EQ(fields[6] & 7, 0);
        ASSERT_GT(fields[5], 0);
        ASSERT_GT(fields[6], 0);
      }
      count++;
    }
    at += len;
  }
  close(fd);
  return count;
}
static pl_val stage_batch(size_t count, uint8_t hash[32]) {
  size_t slot = rt.t->vsp;
  for (size_t i = 0; i < count; i++)
    pl_vpush(rt.t, pl_pin(rt.t, (pl_val)(1000 + i)));
  pl_gc_reserve(rt.t, PL_APP_CELLS(count));
  pl_vpush(rt.t, pl_mk_app_from(rt.t, 0, (uint32_t)count, &rt.t->vstack[slot]));
  rt.t->vstack[slot + count] = pl_nf(rt.t, rt.t->vstack[slot + count]);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[slot + count]));
  char err[256];
  ASSERT(pl_store_save_pin(rt.store, rt.t->vstack[slot + count + 1], hash, err,
                           sizeof(err)),
         "%s", err);
  pl_val out = pl_make(PL_TAG_PIN,
                       pl_pin_resolved(pl_ptr(rt.t->vstack[slot + count + 1])));
  rt.t->vsp = slot;
  return out;
}
TEST(native, checkpoint_serializes_only_final_indexes_and_reuses_subtrees) {
  uint8_t hash[32];
  pl_val root = stage_batch(256, hash);
  ASSERT_EQ(index_records(), 0); /* Ice publishes objects, not index records. */
  uint8_t key[32] = {0};
  for (unsigned i = 0; i < 32; i++) {
    key[0] = (uint8_t)i;
    ASSERT(pl_store_backend_put(rt.store, key, hash, 32));
  }
  ASSERT_EQ(index_records(), 0);
  char err[256];
  ASSERT(pl_store_save_root(rt.store, root, NULL, err, sizeof(err)), "%s", err);
  uint64_t first = 2 * 257 - 1 + 2 * 32 - 1;
  ASSERT_EQ(index_records(), first);
  pl_store_usage usage;
  ASSERT(pl_store_get_usage(rt.store, &usage, err, sizeof(err)), "%s", err);
  ASSERT_EQ(usage.index_bytes, first * 112);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
  /* A changed leaf copies only its path; the rest of the committed tree and
   * cache are retained. Reopen also proves no overlay handles reached disk. */
  uint8_t next[32];
  (void)save_nat(9000, next, true);
  ASSERT_GT(index_records(), first);
  ASSERT_LTE(index_records() - first, 258);
  ASSERT_EQ(pl_store_root_log_head(rt.store), 2);
  close_rt();
  reopen_rt();
  ASSERT_EQ(pl_store_load(rt.t, hash), root);
  pl_cell* app = pl_ptr(pl_pin_body(pl_ptr(root)));
  for (unsigned i = 0; i < 256; i++)
    ASSERT_EQ(pl_pin_body(pl_ptr(pl_app_args(app)[i])), 1000 + i);
  for (unsigned i = 0; i < 32; i++) {
    key[0] = (uint8_t)i;
    uint8_t* bytes;
    size_t len;
    ASSERT(pl_store_backend_get(rt.store, key, &bytes, &len));
    ASSERT_EQ(len, 32);
    ASSERT_MEM_EQ(bytes, hash, 32);
    free(bytes);
  }
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
}
typedef struct index_fault {
  unsigned remaining;
} index_fault;
static bool fail_index(void* ctx, const char* point) {
  index_fault* fault = ctx;
  return strcmp(point, "index") != 0 || --fault->remaining != 0;
}
TEST(native, partial_index_emission_is_reused_on_retry) {
  uint8_t hash[32];
  pl_val root = stage_batch(64, hash);
  char err[256];
  index_fault fault = {.remaining = 7};
  pl_native_set_fault(rt.store, fail_index, &fault);
  ASSERT_FALSE(pl_store_save_root(rt.store, root, NULL, err, sizeof(err)));
  ASSERT_EQ(index_records(), 7);
  ASSERT_FALSE(pl_store_get_root(rt.store, hash));
  ASSERT_EQ(child("empty", NULL, NULL), 0);
  pl_native_set_fault(rt.store, NULL, NULL);
  ASSERT(pl_store_save_root(rt.store, root, hash, err, sizeof(err)), "%s", err);
  ASSERT_EQ(index_records(), 2 * 65 - 1);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
  close_rt();
  reopen_rt();
  ASSERT_EQ(pl_store_load(rt.t, hash), root);
}
TEST(native, failed_checkpoint_allows_index_and_cache_changes_before_retry) {
  uint8_t old[32], row[32], added[32];
  (void)save_nat(42, old, true);
  pl_val root = stage_batch(64, row);
  uint8_t key[32] = {7};
  ASSERT(pl_store_backend_put(rt.store, key, old, 32));
  char err[256];
  pl_native_set_fault(rt.store, fault_return, "after_data_sync");
  ASSERT_FALSE(pl_store_save_root(rt.store, root, NULL, err, sizeof(err)));
  uint64_t emitted = index_records();
  pl_native_set_fault(rt.store, NULL, NULL);
  (void)save_nat(9000, added, false);
  /* Replace a memoized cache leaf twice, and add another branch. Old sealed
   * records must stay valid while all changed ancestor offsets are forgotten.
   */
  ASSERT(pl_store_backend_put(rt.store, key, row, 32));
  ASSERT(pl_store_backend_put(rt.store, key, added, 32));
  uint8_t other[32] = {8};
  ASSERT(pl_store_backend_put(rt.store, other, old, 32));
  ASSERT(pl_store_save_root(rt.store, root, NULL, err, sizeof(err)), "%s", err);
  ASSERT_GT(index_records(), emitted);
  ASSERT_LT(index_records() - emitted, 32);
  ASSERT_EQ(pl_store_root_log_head(rt.store), 2);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
  close_rt();
  reopen_rt();
  uint8_t actual[32], *bytes;
  size_t len;
  ASSERT(pl_store_get_root(rt.store, actual));
  ASSERT_MEM_EQ(actual, row, 32);
  ASSERT(pl_store_backend_get(rt.store, key, &bytes, &len));
  ASSERT_EQ(len, 32);
  ASSERT_MEM_EQ(bytes, added, 32);
  free(bytes);
  ASSERT(pl_store_backend_get(rt.store, other, &bytes, &len));
  ASSERT_MEM_EQ(bytes, old, 32);
  free(bytes);
  ASSERT_EQ(pl_pin_body(pl_ptr(pl_store_load(rt.t, added))), 9000);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
}

TEST(native, committed_index_checksums_are_not_trusted_by_working_overlay) {
  uint8_t hash[32], added[32];
  pl_val root = stage_batch(64, hash);
  char err[256];
  ASSERT(pl_store_save_root(rt.store, root, NULL, err, sizeof(err)), "%s", err);
  (void)save_nat(9000, added, false);
  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  int fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  uint64_t off;
  ASSERT_EQ(pread(fd, &off, 8, (off_t)(PL_NATIVE_GRANULE + 104)), 8);
  /* Locate the immutable leaf for the old root; insertion reuses this leaf
   * even when its ancestors have been copied into the working overlay. */
  uint64_t node[14];
  for (unsigned depth = 0;; depth++) {
    ASSERT_LTE(depth, 256);
    ASSERT_EQ(pread(fd, node, sizeof(node), (off_t)off), sizeof(node));
    uint64_t bit = node[6];
    if (bit == 256)
      break;
    ASSERT_LT(bit, 256);
    unsigned direction = (hash[bit / 8] >> (7 - bit % 8)) & 1u;
    off = node[11 + direction];
  }
  ASSERT_MEM_EQ((uint8_t*)node + 56, hash, 32);
  uint8_t bad = (uint8_t)(node[0] ^ 1);
  ASSERT_EQ(pwrite(fd, &bad, 1, (off_t)off), 1);
  close(fd);
  pl_val pin;
  ASSERT_FALSE(pl_native_load(rt.store, hash, &pin, err, sizeof(err)));
  ASSERT_NOT_NULL(strstr(err, "index"));
  ASSERT_FALSE(pl_store_verify(rt.store, err, sizeof(err)));
}

typedef struct native_reader {
  pl_store* store;
  uint8_t key[32], hash[32];
  bool ok;
} native_reader;
static void* native_read_worker(void* ctx) {
  native_reader* reader = ctx;
  reader->ok = true;
  for (unsigned i = 0; i < 100; i++) {
    uint8_t* bytes = NULL;
    size_t len = 0;
    if (!pl_store_backend_get(reader->store, reader->key, &bytes, &len) ||
        len != 32 || memcmp(bytes, reader->hash, 32) != 0) {
      free(bytes);
      reader->ok = false;
      break;
    }
    free(bytes);
    uint64_t object_len;
    pl_hash* subs = NULL;
    size_t count;
    if (!pl_store_object_info(reader->store, reader->hash, &object_len, &subs,
                              &count, NULL, 0) ||
        count != 0)
      reader->ok = false;
    free(subs);
  }
  return NULL;
}
TEST(native, digest_context_is_serialized_for_writer_and_inspector_threads) {
  uint8_t hash[32], key[32] = {4};
  pl_val root = save_nat(42, hash, true);
  ASSERT(pl_store_backend_put(rt.store, key, hash, 32));
  char err[256];
  ASSERT(pl_store_save_root(rt.store, root, NULL, err, sizeof(err)), "%s", err);
  for (unsigned readonly = 0; readonly < 2; readonly++) {
    native_reader readers[8];
    pthread_t threads[8];
    for (unsigned i = 0; i < 8; i++) {
      readers[i] = (native_reader){.store = rt.store};
      memcpy(readers[i].key, key, 32);
      memcpy(readers[i].hash, hash, 32);
      ASSERT_EQ(
          pthread_create(&threads[i], NULL, native_read_worker, &readers[i]),
          0);
    }
    if (!readonly) {
      uint8_t staged[32];
      for (unsigned i = 0; i < 16; i++)
        (void)save_nat(100 + i, staged, false);
      ASSERT(pl_store_save_root(rt.store, root, NULL, err, sizeof(err)), "%s",
             err);
    }
    for (unsigned i = 0; i < 8; i++) {
      ASSERT_EQ(pthread_join(threads[i], NULL), 0);
      ASSERT(readers[i].ok);
    }
    ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
    if (!readonly) {
      close_rt();
      rt.store = pl_store_new_native_ro(native_dir, err, sizeof(err));
      ASSERT_NOT_NULL(rt.store, "%s", err);
      rt.heap = pl_heap_new(1 << 16, rt.store);
      rt.t = pl_thread_new(rt.heap);
    }
  }
}

static int child_main(int argc, char** argv) {
  if (argc < 6)
    return 90;
  const char* mode = argv[2];
  char err[256];
  bool writer = strcmp(mode, "crash") == 0 ||
                strcmp(mode, "writer-blocked") == 0 ||
                strcmp(mode, "writer-write") == 0;
  pl_store* s = writer ? pl_store_new_native(argv[3], err, sizeof(err))
                       : pl_store_new_native_ro(argv[3], err, sizeof(err));
  if (strcmp(mode, "writer-blocked") == 0)
    return s == NULL && strstr(err, "writer") != NULL ? 0 : 91;
  if (s == NULL) {
    fprintf(stderr, "%s\n", err);
    return 92;
  }
  pl_heap* h = pl_heap_new(1 << 16, s);
  pl_thread* t = pl_thread_new(h);
  uint8_t hash[32];
  int result = 0;
  if (strcmp(mode, "live") == 0) {
    pl_val first = 0;
    for (unsigned i = 0; i < 3; i++) {
      if (i != 0) {
        char c;
        if (read(STDIN_FILENO, &c, 1) != 1)
          return 80;
      }
      if (!pl_store_get_root(s, hash))
        return 81;
      pl_val p = pl_store_load(t, hash);
      if (i == 0)
        first = p;
      if (pl_pin_body(pl_ptr(first)) != 42)
        return 82;
      uint64_t value = pl_pin_body(pl_ptr(p));
      if (write(STDOUT_FILENO, &value, 8) != 8)
        return 83;
    }
  } else if (strcmp(mode, "empty") == 0)
    result = pl_store_get_root(s, hash) ? 93 : 0;
  else if (strcmp(mode, "read") == 0) {
    if (!pl_store_get_root(s, hash))
      result = 94;
    else {
      if (ax_arrlen(s->pins) != 0)
        result = 95;
      pl_val p = pl_store_load(t, hash);
      if (pl_pin_body(pl_ptr(p)) != strtoull(argv[4], NULL, 10) ||
          p != strtoull(argv[5], NULL, 10))
        result = 96;
      if (!pl_store_verify(s, err, sizeof(err))) {
        fprintf(stderr, "%s\n", err);
        result = 97;
      }
    }
  } else if (strcmp(mode, "write") == 0) {
    if (!pl_store_get_root(s, hash))
      return 84;
    pl_val pin = pl_store_load(t, hash);
    signal(SIGSEGV, readonly_fault);
    signal(SIGBUS, readonly_fault);
    ((volatile pl_cell*)pl_ptr(pin))[5] = 99;
    result = 85;
  } else if (strcmp(mode, "writer-write") == 0) {
    /* Verify that completed hardware pages on the writer are PROT_READ. */
    uint8_t first_hash[32];
    pl_vpush(t, pl_pin(t, 42));
    if (!pl_store_save_pin(s, t->vstack[0], first_hash, err, sizeof(err)))
      return 86;
    pl_val first = pl_store_load(t, first_hash);
    /* Advance past at least one 64 KiB granule so first's page is sealed. */
    uint8_t* big = malloc(PL_NATIVE_GRANULE);
    if (big == NULL)
      return 87;
    memset(big, 0x5a, PL_NATIVE_GRANULE);
    pl_vpush(t, pl_nat_from_bytes(t, big, PL_NATIVE_GRANULE));
    free(big);
    pl_vpush(t, pl_pin(t, t->vstack[1]));
    if (!pl_store_save_pin(s, t->vstack[2], hash, err, sizeof(err)))
      return 88;
    signal(SIGSEGV, readonly_fault);
    signal(SIGBUS, readonly_fault);
    ((volatile pl_cell*)pl_ptr(first))[5] = 99;
    result = 89;
  } else if (strcmp(mode, "crash") == 0) {
    pl_native_set_fault(s, fault_crash, argv[4]);
    if (strcmp(argv[4], "grow") == 0) {
      /* Cross the current tail granule so file extension is guaranteed. */
      uint8_t* big = malloc(PL_NATIVE_GRANULE);
      if (big == NULL)
        return 97;
      memset(big, 0x3c, PL_NATIVE_GRANULE);
      pl_vpush(t, pl_nat_from_bytes(t, big, PL_NATIVE_GRANULE));
      free(big);
      pl_vpush(t, pl_pin(t, t->vstack[0]));
      if (!pl_store_save_root(s, t->vstack[1], hash, err, sizeof(err)))
        fprintf(stderr, "%s\n", err);
    } else {
      pl_vpush(t, pl_pin(t, 43));
      if (!pl_store_save_root(s, t->vstack[0], hash, err, sizeof(err)))
        fprintf(stderr, "%s\n", err);
    }
    result = 98; /* every configured crash point must be reached */
  }
  pl_thread_free(t);
  pl_heap_free(h);
  pl_store_free(s);
  return result;
}
int main(int argc, char** argv) {
  if (argc > 1 && strcmp(argv[1], "--native-child") == 0)
    return child_main(argc, argv);
  if (realpath(argv[0], native_binary) == NULL)
    return 99;
  return native_test_main(argc, argv);
}

TEST(native, gc2_preserves_native_terminals_and_code_side_roots) {
  uint8_t hash[32];
  pl_val native = save_nat(777, hash, true);
  pl_cell* p = pl_store_alloc(rt.store, PL_APP_CELLS(1));
  p[0] = pl_hdr_make(PL_K_APP, PL_F_NORMAL, 0, PL_APP_CELLS(1));
  p[1] = 0;
  p[2] = native;
  pl_op_t ops[] = {OP_PUSH_LIT, pl_make(PL_TAG_APP, p), OP_RET};
  pl_code code = {.ops = ops, .nops = 3};
  pl_pin_set_code(pl_ptr(native), &code);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 32);
  ASSERT_EQ(pl_pin_body(pl_ptr(pl_app_args(pl_ptr(ops[1]))[0])), 777);
  pl_pin_set_code(pl_ptr(native), NULL);
  pl_store_gc_collect(rt.store);
  pl_store_gc_wait(rt.store);
  ASSERT_EQ(pl_store_gc_stats(rt.store).allocated_bytes, 0);
  ASSERT_EQ(pl_pin_body(pl_ptr(native)), 777);
  char err[192];
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
}

static uint64_t count_records_of_type(uint64_t want_type) {
  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  int fd = open(path, O_RDONLY);
  ASSERT_GTE(fd, 0);
  struct stat st;
  ASSERT_EQ(fstat(fd, &st), 0);
  uint64_t count = 0, at = 2 * PL_NATIVE_GRANULE;
  while (at < (uint64_t)st.st_size) {
    uint64_t boundary = (at / PL_NATIVE_GRANULE + 1) * PL_NATIVE_GRANULE;
    if (boundary - at < 48) {
      at = boundary;
      continue;
    }
    uint64_t header[6];
    ASSERT_EQ(pread(fd, header, sizeof(header), (off_t)at), sizeof(header));
    uint64_t len = header[4], type = header[5];
    if (len == 0) {
      at = boundary;
      continue;
    }
    if (type == want_type)
      count++;
    at += len;
  }
  close(fd);
  return count;
}

static pl_val make_boxed_tag(const char* text) {
  pl_val v = pl_nat_from_bytes(rt.t, (const uint8_t*)text, strlen(text));
  ASSERT_EQ(pl_tag(v), PL_TAG_NAT);
  return v;
}

TEST(native, head_nat_interning_dedups_persists_and_verifies) {
  static const char tag_a[] = "ConstructorAlphaLongTag";
  static const char tag_b[] = "ConstructorBetaLongTag";
  char err[256];
  uint8_t h1[32], h2[32], h3[32], h4[32], h5[32];

  /* Two distinct GC1 boxed nats with identical bytes used as APP heads in
   * different PINs must collapse to one N_NAT record and identical pl_val. */
  size_t base = rt.t->vsp;
  pl_vpush(rt.t, make_boxed_tag(tag_a));
  pl_gc_reserve(rt.t, PL_APP_CELLS(1));
  pl_val arg1 = 11;
  pl_vpush(rt.t, pl_mk_app_from(rt.t, rt.t->vstack[base], 1, &arg1));
  rt.t->vstack[base + 1] = pl_nf(rt.t, rt.t->vstack[base + 1]);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[base + 1]));
  ASSERT(
      pl_store_save_pin(rt.store, rt.t->vstack[base + 2], h1, err, sizeof(err)),
      "%s", err);
  pl_val pin1 = pl_store_load(rt.t, h1);
  rt.t->vsp = base;

  /* Second PIN with a fresh GC1 copy of tag_a plus an inline arg copy of the
   * same nat, and a second APP headed by tag_b. */
  pl_vpush(rt.t, make_boxed_tag(tag_a));
  pl_vpush(rt.t, make_boxed_tag(tag_b));
  pl_gc_reserve(rt.t, PL_APP_CELLS(2) + PL_APP_CELLS(1));
  pl_val b_arg = 22;
  pl_val app_b = pl_mk_app_from(rt.t, rt.t->vstack[base + 1], 1, &b_arg);
  pl_val a_args[2] = {rt.t->vstack[base], app_b};
  pl_vpush(rt.t, pl_mk_app_from(rt.t, rt.t->vstack[base], 2, a_args));
  rt.t->vstack[base + 2] = pl_nf(rt.t, rt.t->vstack[base + 2]);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[base + 2]));
  ASSERT(pl_store_save_root(rt.store, rt.t->vstack[base + 3], h2, err,
                            sizeof(err)),
         "%s", err);
  pl_val pin2 = pl_store_load(rt.t, h2);
  rt.t->vsp = base;

  pl_cell* app1 = pl_ptr(pl_pin_body(pl_ptr(pin1)));
  pl_cell* app2 = pl_ptr(pl_pin_body(pl_ptr(pin2)));
  pl_val head1 = pl_app_head(app1);
  pl_val head2 = pl_app_head(app2);
  pl_val inline_arg = pl_app_args(app2)[0];
  pl_val head_b = pl_app_head(pl_ptr(pl_app_args(app2)[1]));

  ASSERT_EQ(head1, head2);
  ASSERT_EQ(pl_tag(head1), PL_TAG_NAT);
  ASSERT(pl_nat_is_interned(pl_ptr(head1)));
  ASSERT(pl_nat_is_interned(pl_ptr(head_b)));
  ASSERT_NEQ(head1, head_b);
  ASSERT_FALSE(pl_nat_eq(head1, head_b));
  ASSERT(pl_nat_eq(head1, head2));
  /* Inline non-head arg copy stays un-interned but compares equal. */
  ASSERT_FALSE(pl_nat_is_interned(pl_ptr(inline_arg)));
  ASSERT_NEQ(head2, inline_arg);
  ASSERT(pl_nat_eq(head2, inline_arg));
  /* Mixed interned vs fresh GC1 nat equality. */
  pl_vpush(rt.t, make_boxed_tag(tag_a));
  pl_vpush(rt.t, make_boxed_tag(tag_b));
  ASSERT(pl_nat_eq(head1, rt.t->vstack[base]));
  ASSERT_FALSE(pl_nat_eq(head1, rt.t->vstack[base + 1]));
  rt.t->vsp = base;
  ASSERT_EQ(count_records_of_type(5), 2); /* exactly tag_a and tag_b */

  /* Re-staging an already-interned head as an APP head reuses N_NAT without
   * creating another record; pinning it directly strips PL_F_NAT_INTERNED. */
  pl_vpush(rt.t, head1);
  pl_gc_reserve(rt.t, PL_APP_CELLS(1));
  pl_val arg3 = 33;
  pl_vpush(rt.t, pl_mk_app_from(rt.t, rt.t->vstack[base], 1, &arg3));
  rt.t->vstack[base + 1] = pl_nf(rt.t, rt.t->vstack[base + 1]);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[base + 1]));
  ASSERT(
      pl_store_save_pin(rt.store, rt.t->vstack[base + 2], h3, err, sizeof(err)),
      "%s", err);
  pl_val pin3 = pl_store_load(rt.t, h3);
  ASSERT_EQ(pl_app_head(pl_ptr(pl_pin_body(pl_ptr(pin3)))), head1);
  rt.t->vsp = base;

  pl_vpush(rt.t, pl_pin(rt.t, head1));
  ASSERT(pl_store_save_root(rt.store, rt.t->vstack[base], h4, err, sizeof(err)),
         "%s", err);
  pl_val pin4 = pl_store_load(rt.t, h4);
  pl_val body4 = pl_pin_body(pl_ptr(pin4));
  ASSERT_FALSE(pl_nat_is_interned(pl_ptr(body4)));
  ASSERT(pl_nat_eq(body4, head1));
  ASSERT_EQ(count_records_of_type(5), 2);
  rt.t->vsp = base;

  /* Usage accounting and full scrub verification. */
  pl_store_usage usage;
  ASSERT(pl_store_get_usage(rt.store, &usage, err, sizeof(err)), "%s", err);
  ASSERT_EQ(usage.committed_bytes, usage.object_bytes + usage.index_bytes +
                                       usage.journal_bytes +
                                       usage.overhead_bytes);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);

  /* Uncommitted Ice with a third boxed head nat is discarded on reopen. */
  pl_vpush(rt.t, make_boxed_tag("EphemeralIcedOnlyTagName"));
  pl_gc_reserve(rt.t, PL_APP_CELLS(1));
  pl_val arg5 = 55;
  pl_vpush(rt.t, pl_mk_app_from(rt.t, rt.t->vstack[base], 1, &arg5));
  rt.t->vstack[base + 1] = pl_nf(rt.t, rt.t->vstack[base + 1]);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[base + 1]));
  ASSERT(
      pl_store_save_pin(rt.store, rt.t->vstack[base + 2], h5, err, sizeof(err)),
      "%s", err);
  ASSERT_EQ(count_records_of_type(5), 3);
  rt.t->vsp = base;

  /* Reopen preserves addresses of committed N_NATs and drops uncommitted one.
   */
  close_rt();
  reopen_rt();
  ASSERT_EQ(count_records_of_type(5), 2);
  ASSERT_EQ(pl_app_head(pl_ptr(pl_pin_body(pl_ptr(pl_store_load(rt.t, h1))))),
            head1);
  ASSERT_EQ(pl_app_head(pl_ptr(pl_pin_body(pl_ptr(pl_store_load(rt.t, h2))))),
            head1);
  ASSERT_EQ(pl_app_head(pl_ptr(pl_pin_body(pl_ptr(pl_store_load(rt.t, h3))))),
            head1);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);

  /* Tampering with an N_NAT payload (even with a valid checksum) is caught. */
  uint64_t nat_off = pl_addr(head1) - PL_NATIVE_BASE - 48;
  close_rt();
  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  int fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  uint64_t len;
  ASSERT_EQ(pread(fd, &len, 8, (off_t)(nat_off + 32)), 8);
  uint8_t* bytes = malloc((size_t)len);
  ASSERT_NOT_NULL(bytes);
  ASSERT_EQ(pread(fd, bytes, (size_t)len, (off_t)nat_off), (ssize_t)len);
  bytes[48 + 8] ^= 1; /* flip a limb bit and recompute checksum */
  ax_sha256(bytes + 32, (size_t)len - 32, bytes);
  ASSERT_EQ(pwrite(fd, bytes, (size_t)len, (off_t)nat_off), (ssize_t)len);
  close(fd);
  free(bytes);
  reopen_rt();
  ASSERT_FALSE(pl_store_verify(rt.store, err, sizeof(err)));
}

TEST(native, head_nat_verifier_rejects_inline_boxed_head_and_fault_retry) {
  static const char tag[] = "RejectInlineHeadLongTag";
  char err[256];
  uint8_t h[32];

  size_t base = rt.t->vsp;
  pl_vpush(rt.t, make_boxed_tag(tag));
  pl_gc_reserve(rt.t, PL_APP_CELLS(2));
  pl_val args[2] = {rt.t->vstack[base], 7};
  pl_vpush(rt.t, pl_mk_app_from(rt.t, rt.t->vstack[base], 2, args));
  rt.t->vstack[base + 1] = pl_nf(rt.t, rt.t->vstack[base + 1]);
  pl_vpush(rt.t, pl_pin(rt.t, rt.t->vstack[base + 1]));

  /* Fault at N_NAT publication must fail staging cleanly and succeed on retry.
   */
  pl_native_set_fault(rt.store, fault_return, "nat");
  ASSERT_FALSE(
      pl_store_save_pin(rt.store, rt.t->vstack[base + 2], h, err, sizeof(err)));
  ASSERT_FALSE(pl_pin_is_hashed(rt.t->vstack[base + 2]));
  pl_native_set_fault(rt.store, NULL, NULL);
  ASSERT(
      pl_store_save_root(rt.store, rt.t->vstack[base + 2], h, err, sizeof(err)),
      "%s", err);
  pl_val pin = pl_store_load(rt.t, h);
  rt.t->vsp = base;

  /* Pointing APP.head at the inline arg nat inside N_OBJECT must fail verify,
   * even with a recomputed record checksum (content hash is unchanged!). */
  pl_cell* app = pl_ptr(pl_pin_body(pl_ptr(pin)));
  pl_val inline_copy = pl_app_args(app)[0];
  uint64_t obj_off = pl_addr(pin) - PL_NATIVE_BASE - 48;
  uint64_t head_field_off =
      pl_addr(pl_pin_body(pl_ptr(pin))) + 8 - PL_NATIVE_BASE - obj_off;
  close_rt();

  char path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  int fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  uint64_t len;
  ASSERT_EQ(pread(fd, &len, 8, (off_t)(obj_off + 32)), 8);
  uint8_t* bytes = malloc((size_t)len);
  ASSERT_NOT_NULL(bytes);
  ASSERT_EQ(pread(fd, bytes, (size_t)len, (off_t)obj_off), (ssize_t)len);
  memcpy(bytes + head_field_off, &inline_copy, 8);
  ax_sha256(bytes + 32, (size_t)len - 32, bytes);
  ASSERT_EQ(pwrite(fd, bytes, (size_t)len, (off_t)obj_off), (ssize_t)len);
  close(fd);
  free(bytes);

  reopen_rt();
  ASSERT_FALSE(pl_store_verify(rt.store, err, sizeof(err)));
}

TEST(native, staging_and_checkpoints_pack_within_granules) {
  uint8_t hashes[64][32];
  for (uint64_t i = 0; i < 64; i++)
    (void)save_nat(1000 + i, hashes[i], false);

  char path[256], err[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);
  struct stat st;
  ASSERT_EQ(stat(path, &st), 0);
  /* 64 small Ice pins (~104 B each) must fit in one data granule, not 64. */
  ASSERT_LTE((uint64_t)st.st_size, 3 * PL_NATIVE_GRANULE);

  uint8_t roots[50][32];
  for (uint64_t i = 0; i < 50; i++)
    (void)save_nat(2000 + i, roots[i], true);

  ASSERT_EQ(stat(path, &st), 0);
  /* 50 small Save checkpoints + 64 staged pins fit in a handful of granules. */
  ASSERT_LTE((uint64_t)st.st_size, 6 * PL_NATIVE_GRANULE);

  pl_store_usage u;
  ASSERT(pl_store_get_usage(rt.store, &u, err, sizeof(err)), "%s", err);
  ASSERT_NEQ(u.committed_bytes % PL_NATIVE_GRANULE, 0);
  ASSERT_LT(u.overhead_bytes, 3 * PL_NATIVE_GRANULE);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);

  close_rt();
  reopen_rt();
  for (uint64_t i = 0; i < 64; i++)
    ASSERT_EQ(pl_pin_body(pl_ptr(pl_store_load(rt.t, hashes[i]))), 1000 + i);
  for (uint64_t i = 0; i < 50; i++)
    ASSERT_EQ(pl_pin_body(pl_ptr(pl_store_load(rt.t, roots[i]))), 2000 + i);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
}

TEST(native, reopen_appends_into_partial_tail_and_accepts_v2_layout) {
  uint8_t h1[32], h2[32], h3[32];
  char err[256], path[256];
  snprintf(path, sizeof(path), "%s/arena.dat", native_dir);

  pl_val p1 = save_nat(42, h1, true);
  pl_store_usage u1;
  ASSERT(pl_store_get_usage(rt.store, &u1, err, sizeof(err)), "%s", err);
  ASSERT_GT(u1.committed_bytes, 2 * PL_NATIVE_GRANULE);
  ASSERT_LT(u1.committed_bytes, 3 * PL_NATIVE_GRANULE);
  close_rt();

  /* Even a file truncated to exact committed_bytes must open cleanly in RO and
   * RW modes (writer extends back to the granule boundary). */
  int fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  ASSERT_EQ(ftruncate(fd, (off_t)u1.committed_bytes), 0);
  close(fd);

  char addr[64];
  snprintf(addr, sizeof(addr), "%llu", (unsigned long long)p1);
  ASSERT_EQ(child("read", "42", addr), 0);

  reopen_rt();
  pl_val p2 = save_nat(43, h2, true);
  /* Both pins live in the same first data granule after reopen. */
  ASSERT_LT(pl_addr(p2) - PL_NATIVE_BASE, 3 * PL_NATIVE_GRANULE);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);

  close_rt();
  reopen_rt();
  ASSERT_EQ(pl_store_load(rt.t, h1), p1);
  ASSERT_EQ(pl_store_load(rt.t, h2), p2);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);

  /* Rewrite a non-empty checkpoint as layout v2 (granule-aligned end and
   * pack_bytes) and verify v2 rejection of unaligned ends, v2 RO/RW verify,
   * and seamless v2 -> v3 upgrade on next Save. */
  close_rt();
  ASSERT_EQ(unlink(path), 0);
  reopen_rt();
  uint8_t hv2[32];
  pl_val pv2 = save_nat(77, hv2, true);
  close_rt();

  fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  /* Slot 1 holds generation 2 (unaligned end). Marking it v2 without
   * granule-aligning end must fail validation and fall back to slot 0. */
  rewrite_super(fd, 1, 48, 2); /* layout = N_LAYOUT_V2 */
  close(fd);
  ASSERT_EQ(child("empty", NULL, NULL), 0);

  /* Now granule-align slot 1's end and its journal pack_bytes to form a valid
   * non-empty v2 image, and also reject a non-8-byte-aligned v3 end. */
  fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  uint64_t j_off = 0;
  ASSERT_EQ(pread(fd, &j_off, 8, (off_t)(PL_NATIVE_GRANULE + 120)), 8);
  uint8_t jrec[120];
  ASSERT_EQ(pread(fd, jrec, sizeof(jrec), (off_t)j_off), sizeof(jrec));
  uint64_t v2_end = 3 * PL_NATIVE_GRANULE;
  memcpy(jrec + 104, &v2_end, 8); /* entry.pack_bytes */
  ax_sha256(jrec + 32, sizeof(jrec) - 32, jrec);
  ASSERT_EQ(pwrite(fd, jrec, sizeof(jrec), (off_t)j_off), sizeof(jrec));
  rewrite_super(fd, 1, 96, v2_end); /* sb->end = 3 * PL_NATIVE_GRANULE */
  rewrite_super(fd, 0, 48, 2);      /* slot 0 also v2 */
  close(fd);

  snprintf(addr, sizeof(addr), "%llu", (unsigned long long)pv2);
  ASSERT_EQ(child("read", "77", addr), 0);
  reopen_rt();
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
  (void)save_nat(99, h3, true); /* upgrades v2 -> v3 in slot 0 */
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
  close_rt();
  reopen_rt();
  ASSERT_EQ(pl_pin_body(pl_ptr(pl_store_load(rt.t, hv2))), 77);
  ASSERT_EQ(pl_pin_body(pl_ptr(pl_store_load(rt.t, h3))), 99);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);

  /* A v3 superblock with a non-8-byte-aligned end must be rejected. */
  close_rt();
  fd = open(path, O_RDWR);
  ASSERT_GTE(fd, 0);
  uint64_t bad_end = 3 * PL_NATIVE_GRANULE + 4;
  rewrite_super(fd, 0, 96, bad_end);
  close(fd);
  reopen_rt();
  /* Falls back to valid v2 slot 1 (root 77). */
  ASSERT(pl_store_get_root(rt.store, h3));
  ASSERT_MEM_EQ(h3, hv2, 32);
  ASSERT(pl_store_verify(rt.store, err, sizeof(err)), "%s", err);
}

TEST(native, writer_seals_completed_pages_in_process) {
  close_rt();
  int result = child("writer-write", NULL, NULL);
  ASSERT(result == 128 + SIGBUS || result == 128 + SIGSEGV);
  reopen_rt();
}
