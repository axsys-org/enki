#include "../include/bridge.h"
#include "../../axsys/include/axsys/diag.h"
#include <nogfx/nogfx.h>
#include <fstream>
#include <sstream>
#include <shrine/font.h>
#include <shrine/input_sdl.h>
#include <SDL3/SDL_metal.h>
#include <unicode/ubidi.h>
#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/uscript.h>
#include <unicode/ustring.h>
#include <unicode/utf8.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_STROKER_H
#include FT_OUTLINE_H
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#ifdef __APPLE__
#include <TargetConditionals.h>
#include <dlfcn.h>
#include <pthread.h>
#endif
namespace {
constexpr size_t limit = 16 * 1024 * 1024;
struct V {
  bool isrow = false;
  std::vector<uint8_t> b;
  std::vector<V> a;
};
struct Error : std::runtime_error {
  unsigned code;
  std::string domain;
  Error(std::string s, unsigned c = 1, std::string d = "bridge")
      : runtime_error(s), code(c), domain(d) {}
};
void require(bool b, const char* s) {
  if (!b)
    throw Error(s);
}
V num(uint64_t n) {
  V v;
  while (n) {
    v.b.push_back(uint8_t(n));
    n >>= 8;
  }
  return v;
}
V row(std::initializer_list<V> xs) {
  V v;
  v.isrow = true;
  v.a = xs;
  return v;
}
V rows(std::vector<V> xs) {
  V v;
  v.isrow = true;
  v.a = std::move(xs);
  return v;
}
size_t length(const V& v) {
  require(v.isrow || v.b.empty(), "expected row");
  return v.a.size();
}
const V& at(const V& v, size_t i) {
  require(i < length(v), "row index out of bounds");
  return v.a[i];
}
uint64_t uint(const V& v) {
  require(!v.isrow && v.b.size() <= 8, "expected u64");
  uint64_t n = 0;
  for (size_t i = v.b.size(); i; i--)
    n = (n << 8) | v.b[i - 1];
  return n;
}
void record(const V& v, size_t n, unsigned version) {
  require(length(v) == n + version, "incorrect record arity");
  if (version)
    require(uint(at(v, 0)) == 1, "unsupported record version");
}
std::vector<uint8_t> bytes(const V& v) {
  require(!v.isrow && !v.b.empty() && v.b.back() == 1, "expected sentinel bar");
  return {v.b.begin(), v.b.end() - 1};
}
V bar(const void* p, size_t n) {
  require(n < limit, "byte limit");
  require(p || !n, "null bytes");
  V v;
  if (n)
    v.b.assign((const uint8_t*)p, (const uint8_t*)p + n);
  v.b.push_back(1);
  return v;
}
V text(const char* p) {
  return bar(p, strlen(p));
}
V cord(const std::string& s) {
  V v;
  v.b.assign(s.begin(), s.end());
  return v;
}
V absent() {
  return row({num(0)});
}
V some(V v) {
  return row({num(1), std::move(v)});
}
bool present(const V& v) {
  size_t n = length(v);
  require(n == 1 || n == 2, "invalid option");
  uint64_t tag = uint(at(v, 0));
  require((tag == 0 && n == 1) || (tag == 1 && n == 2), "invalid option");
  return tag == 1;
}
V parse(const uint8_t*& p, const uint8_t* end, unsigned depth, size_t& count) {
  require(depth <= 64 && ++count <= 1000000 && end - p >= 5,
          "invalid input encoding");
  unsigned tag = *p++;
  uint32_t n = 0;
  for (unsigned i = 0; i < 4; i++)
    n |= uint32_t(*p++) << (i * 8);
  V v;
  require(n <= limit, "input limit");
  if (tag == 0) {
    require(size_t(end - p) >= n, "truncated input");
    v.b.assign(p, p + n);
    p += n;
  } else {
    require(tag == 1 && n <= 1000000, "invalid row");
    v.isrow = true;
    for (uint32_t i = 0; i < n; i++)
      v.a.push_back(parse(p, end, depth + 1, count));
  }
  return v;
}
void encode(const V& v, std::vector<uint8_t>& b, unsigned depth = 0) {
  require(depth <= 64, "reply nesting limit");
  size_t n = v.isrow ? v.a.size() : v.b.size();
  require(n <= limit && b.size() + 5 + n <= limit, "reply limit");
  b.push_back(v.isrow ? 1 : 0);
  for (unsigned i = 0; i < 4; i++)
    b.push_back(uint8_t(n >> (8 * i)));
  if (v.isrow) {
    for (auto& x : v.a)
      encode(x, b, depth + 1);
  } else
    b.insert(b.end(), v.b.begin(), v.b.end());
}
struct FontOptCache {
  bool has_encoding = false;
  V encoding_info;
  std::unordered_map<uint32_t, V> glyphs;
};
constexpr size_t kFontGlyphCacheMaxEntries = 8192;
struct N;
struct H;
struct TimelineWaiter;
using P = std::shared_ptr<N>;
std::atomic<uint32_t> g_in_frame_count{0};
void unregister_resource(N* p);
void unregister_recording(N* p);
void stop_timeline_waiter(const std::shared_ptr<TimelineWaiter>& w);
struct N {
  std::string kind;
  void* ptr = nullptr;
  std::function<void()> destroy;
  std::vector<P> deps;
  std::vector<P> timestamps;
  std::vector<std::weak_ptr<N>> pool_cmds;
  std::vector<std::weak_ptr<N>> cmd_views;
  std::vector<std::weak_ptr<H>> my_wrappers;
  std::shared_ptr<TimelineWaiter> tl_waiter;
  std::weak_ptr<N> parent;
  size_t res_idx = SIZE_MAX;
  size_t rec_idx = SIZE_MAX;
  uint64_t generation = 0, parent_generation = 0, offset = 0, size = 0,
           serial = 0, value = 0;
  unsigned state = 0, memory = 0;
  std::atomic<bool> closed{false};
  bool ready = false, manual = false;
  nogfx_gpu_heap gpu{};
  nogfx_texture_heap texheap{};
  nogfx_texture_desc texture{};
  V result;
  std::string result_kind;
  size_t result_count = 0;
  uintptr_t session = 0;
  std::mutex op_mu;
  std::unordered_map<uint64_t, FontOptCache> glyph_cache;
  size_t glyph_cache_entries = 0;
  std::unordered_map<uintptr_t, uint64_t> wait_deadlines;
  ~N() {
    if (tl_waiter) {
      auto w = std::move(tl_waiter);
      stop_timeline_waiter(w);
    }
    if (res_idx != SIZE_MAX || rec_idx != SIZE_MAX) {
      unregister_recording(this);
      unregister_resource(this);
    }
    if (kind == "Commands" && ready) {
      ready = false;
      uint32_t prev = g_in_frame_count.load(std::memory_order_relaxed);
      while (prev > 0 && !g_in_frame_count.compare_exchange_weak(
                             prev, prev - 1, std::memory_order_acq_rel,
                             std::memory_order_relaxed)) {
      }
    }
    if (destroy)
      destroy();
  }
};
struct H {
  P p;
  bool stale = false;
};
std::recursive_mutex mutex;
std::vector<P> garbage;
struct Flight {
  P device, timeline;
  uint64_t value;
  std::vector<P> commands;
};
std::vector<Flight> flights;
std::vector<std::weak_ptr<N>> hosts;
std::vector<std::pair<N*, std::weak_ptr<N>>> resources;
std::vector<std::pair<N*, std::weak_ptr<N>>> active_recording_cmds;
bool weak_dirty = false;
uint32_t poll_compact_ticks = 0;
void register_resource(const P& p) {
  if (!p || p->res_idx != SIZE_MAX)
    return;
  p->res_idx = resources.size();
  resources.emplace_back(p.get(), p);
}
void unregister_resource(N* p) {
  std::lock_guard<std::recursive_mutex> g(mutex);
  size_t idx = p->res_idx;
  if (idx == SIZE_MAX || idx >= resources.size() || resources[idx].first != p)
    return;
  size_t last = resources.size() - 1;
  if (idx != last) {
    resources[idx] = std::move(resources[last]);
    resources[idx].first->res_idx = idx;
  }
  resources.pop_back();
  p->res_idx = SIZE_MAX;
}
void register_recording(const P& p) {
  if (!p || p->rec_idx != SIZE_MAX)
    return;
  p->rec_idx = active_recording_cmds.size();
  active_recording_cmds.emplace_back(p.get(), p);
}
void unregister_recording(N* p) {
  std::lock_guard<std::recursive_mutex> g(mutex);
  size_t idx = p->rec_idx;
  if (idx == SIZE_MAX || idx >= active_recording_cmds.size() ||
      active_recording_cmds[idx].first != p)
    return;
  size_t last = active_recording_cmds.size() - 1;
  if (idx != last) {
    active_recording_cmds[idx] = std::move(active_recording_cmds[last]);
    active_recording_cmds[idx].first->rec_idx = idx;
  }
  active_recording_cmds.pop_back();
  p->rec_idx = SIZE_MAX;
}
std::vector<uintptr_t> closing_sessions;
std::deque<std::pair<uintptr_t, V>> diagnostics;
thread_local uintptr_t calling_session = 0;
thread_local std::string last_error;
thread_local std::vector<P>* deferred_resources = nullptr;
std::vector<uintptr_t> muted;
void clear_cmd_ready(const P& cmd) {
  if (cmd && cmd->ready) {
    cmd->ready = false;
    uint32_t prev = g_in_frame_count.load(std::memory_order_relaxed);
    while (prev > 0 && !g_in_frame_count.compare_exchange_weak(
                           prev, prev - 1, std::memory_order_acq_rel,
                           std::memory_order_relaxed)) {
    }
  }
}
void error_callback(const char* msg, bool fatal) {
  try {
    last_error = msg ? msg : "native error";
    if (last_error.size() > 16384)
      last_error.resize(16384);
    std::lock_guard<std::recursive_mutex> g(mutex);
    if (std::find(muted.begin(), muted.end(), calling_session) == muted.end()) {
      if (diagnostics.size() == 4096)
        diagnostics.pop_front();
      diagnostics.emplace_back(calling_session,
                               row({num(fatal), text(last_error.c_str())}));
    }
  } catch (...) {
  }
}
std::mutex g_render_thread_mu;
bool g_render_thread_set = false;
std::thread::id g_render_thread_id{};
std::atomic<void (*)(void)> g_wake_cb{nullptr};
struct TimelineWaiter {
  std::mutex mu;
  std::condition_variable cv;
  P timeline;
  uint64_t wait_val = 0;
  bool in_wait = false;
  bool stop = false;
  std::thread th;
};
struct PendingUnsubmittedWait {
  std::weak_ptr<N> timeline;
  uint64_t want = 0;
};
std::vector<PendingUnsubmittedWait> g_unsubmitted_waits;

void stop_timeline_waiter(const std::shared_ptr<TimelineWaiter>& w) {
  if (!w)
    return;
  {
    std::lock_guard<std::mutex> lk(w->mu);
    w->stop = true;
    w->cv.notify_all();
  }
  if (w->th.joinable()) {
    if (w->th.get_id() == std::this_thread::get_id())
      w->th.detach();
    else
      w->th.join();
  }
}

void arm_timeline_wake(const P& tl, uint64_t want) {
  if (!tl || tl->closed.load(std::memory_order_acquire) || want == 0)
    return;
  auto* sem = (nogfx_timeline_semaphore*)tl->ptr;
  if (!sem)
    return;
  if (nogfx_timeline_completed_value(sem) >= want) {
    auto cb = g_wake_cb.load(std::memory_order_acquire);
    if (cb)
      cb();
    return;
  }
  /* Never block a worker thread on an unsubmitted timeline value; record it
   * and arm the blocking wait as soon as GfxSubmit advances tl->value >= want.
   */
  if (want > tl->value) {
    for (auto& u : g_unsubmitted_waits) {
      if (u.timeline.lock() == tl && u.want == want)
        return;
    }
    g_unsubmitted_waits.push_back(PendingUnsubmittedWait{tl, want});
    return;
  }
  if (!tl->tl_waiter) {
    auto w = std::make_shared<TimelineWaiter>();
    w->th = std::thread([w] {
      ax_diag_set_thread_name("GPU-Timeline-Wake");
      for (;;) {
        P tl_ref;
        uint64_t target = 0;
        {
          std::unique_lock<std::mutex> lk(w->mu);
          w->cv.wait(lk, [&] { return w->stop || w->wait_val != 0; });
          if (w->stop && w->wait_val == 0)
            break;
          target = w->wait_val;
          tl_ref = w->timeline;
          w->in_wait = true;
        }
        if (tl_ref && tl_ref->ptr && target > 0) {
          nogfx_wait_timeline(nogfx_timeline_point{
              (nogfx_timeline_semaphore*)tl_ref->ptr, target});
        }
        P drop_ref;
        {
          std::lock_guard<std::mutex> lk(w->mu);
          w->in_wait = false;
          if (w->wait_val == target) {
            w->wait_val = 0;
            drop_ref = std::move(w->timeline);
          }
          w->cv.notify_all();
        }
        /* Return any strong timeline refs to bridge garbage under mutex so
         * nogfx_destroy_timeline_semaphore never runs on the waiter thread. */
        if (tl_ref || drop_ref) {
          std::lock_guard<std::recursive_mutex> g(mutex);
          if (tl_ref)
            garbage.push_back(std::move(tl_ref));
          if (drop_ref)
            garbage.push_back(std::move(drop_ref));
          weak_dirty = true;
        }
        auto cb = g_wake_cb.load(std::memory_order_acquire);
        if (cb)
          cb();
      }
    });
    tl->tl_waiter = std::move(w);
  }
  auto& w = tl->tl_waiter;
  {
    std::lock_guard<std::mutex> lk(w->mu);
    if (w->stop)
      return;
    if (w->wait_val == 0 || want < w->wait_val) {
      w->wait_val = want;
      w->timeline = tl;
      w->cv.notify_one();
    }
  }
}

void promote_unsubmitted_waits(const P& tl, uint64_t submitted_val) {
  if (g_unsubmitted_waits.empty() || !tl)
    return;
  std::vector<uint64_t> ready_wants;
  g_unsubmitted_waits.erase(
      std::remove_if(g_unsubmitted_waits.begin(), g_unsubmitted_waits.end(),
                     [&](const PendingUnsubmittedWait& u) {
                       auto sp = u.timeline.lock();
                       if (!sp || sp->closed.load(std::memory_order_acquire))
                         return true;
                       if (sp == tl && u.want <= submitted_val) {
                         ready_wants.push_back(u.want);
                         return true;
                       }
                       return false;
                     }),
      g_unsubmitted_waits.end());
  for (uint64_t want : ready_wants)
    arm_timeline_wake(tl, want);
}

void arm_device_idle_wake(const P& dev) {
  std::unordered_map<N*, std::pair<P, uint64_t>> max_by_tl;
  for (auto& f : flights) {
    if (f.device == dev && f.timeline) {
      auto& slot = max_by_tl[f.timeline.get()];
      if (!slot.first || f.value > slot.second)
        slot = {f.timeline, f.value};
    }
  }
  for (auto& [raw, pair] : max_by_tl)
    arm_timeline_wake(pair.first, pair.second);
}
#if defined(__APPLE__) && !TARGET_OS_IPHONE
std::mutex g_os_main_mu;
std::condition_variable g_os_main_cv;
size_t g_os_main_inflight = 0;
std::atomic<bool> g_os_main_active{false};
std::atomic<bool> g_os_main_stop{false};
std::atomic<uint32_t> g_os_main_wake_event{0};
struct MacHostEntry {
  std::weak_ptr<N> host;
  std::vector<std::weak_ptr<N>> windows;
};
std::mutex g_mac_hosts_mu;
std::vector<MacHostEntry> g_mac_hosts;
#endif

/* ── Diagnostic GPU Timeline Completion Observer & Autonomous Replay ───── */
struct GpuObsItem {
  P timeline;
  uint64_t serial = 0;
  uint64_t submit_ns = 0;
};
std::mutex g_gpu_obs_mu;
std::condition_variable g_gpu_obs_cv;
std::deque<GpuObsItem> g_gpu_obs_q;
bool g_gpu_obs_running = false;
bool g_gpu_obs_stop = false;
std::thread g_gpu_obs_thread;

void gpu_obs_enqueue(const P& tl, uint64_t serial, uint64_t submit_ns) {
  if (!tl || !ax_diag_enabled())
    return;
  std::lock_guard<std::mutex> g(g_gpu_obs_mu);
  if (!g_gpu_obs_running) {
    g_gpu_obs_running = true;
    g_gpu_obs_stop = false;
    g_gpu_obs_thread = std::thread([] {
      ax_diag_set_thread_name("GPU-Timeline-Observer");
      for (;;) {
        GpuObsItem item;
        {
          std::unique_lock<std::mutex> lk(g_gpu_obs_mu);
          g_gpu_obs_cv.wait(
              lk, [] { return g_gpu_obs_stop || !g_gpu_obs_q.empty(); });
          if (g_gpu_obs_stop && g_gpu_obs_q.empty())
            break;
          item = g_gpu_obs_q.front();
          g_gpu_obs_q.pop_front();
        }
        while (!item.timeline->closed.load(std::memory_order_acquire)) {
          uint64_t done = nogfx_timeline_completed_value(
              (nogfx_timeline_semaphore*)item.timeline->ptr);
          if (done >= item.serial) {
            uint64_t now = ax_diag_now_ns();
            ax_diag_emit_at(now, AX_DCAT_GPU, AX_DK_GFX_GPU_DONE,
                            AX_DPH_INSTANT, item.serial,
                            now >= item.submit_ns ? (now - item.submit_ns) : 0,
                            item.submit_ns, 0);
            break;
          }
          if (g_gpu_obs_stop)
            break;
          std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
      }
    });
    g_gpu_obs_thread.detach();
  }
  g_gpu_obs_q.push_back(GpuObsItem{tl, serial, submit_ns});
  g_gpu_obs_cv.notify_one();
}

struct ReplayCmd {
  double t_ms = 0.0;
  std::string kind;
  double a = 0.0;
  double b = 0.0;
  int64_t c = 0;
  std::string text;
};
std::atomic<bool> g_replay_started{false};
std::atomic<bool> g_replay_first_present{false};
std::atomic<uint32_t> g_replay_win_id{0};
std::mutex g_replay_mu;
std::condition_variable g_replay_cv;

static std::vector<ReplayCmd> load_replay_csv(const char* path) {
  std::vector<ReplayCmd> cmds;
  std::ifstream in(path);
  if (!in)
    return cmds;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#')
      continue;
    std::vector<std::string> cols;
    std::stringstream ss(line);
    std::string tok;
    while (std::getline(ss, tok, ','))
      cols.push_back(tok);
    if (cols.size() < 2)
      continue;
    ReplayCmd rc;
    rc.t_ms = std::stod(cols[0]);
    rc.kind = cols[1];
    if (cols.size() > 2 && !cols[2].empty())
      rc.a = std::stod(cols[2]);
    if (cols.size() > 3 && !cols[3].empty())
      rc.b = std::stod(cols[3]);
    if (cols.size() > 4 && !cols[4].empty())
      rc.c = std::stoll(cols[4]);
    if (cols.size() > 5)
      rc.text = cols[5];
    cmds.push_back(std::move(rc));
  }
  return cmds;
}

static void maybe_start_replay_thread(uint32_t win_id) {
  const char* path = getenv("SHRINE_REPLAY");
  if (!path || !path[0])
    return;
  g_replay_win_id.store(win_id, std::memory_order_release);
  bool expected = false;
  if (!g_replay_started.compare_exchange_strong(expected, true,
                                                std::memory_order_acq_rel))
    return;
  std::string path_copy(path);
  std::thread([path_copy] {
    ax_diag_set_thread_name("Replay-Injector");
    auto cmds = load_replay_csv(path_copy.c_str());
    if (cmds.empty())
      return;
    /* Wait until first frame is presented (or 1.5s timeout for no_present). */
    {
      std::unique_lock<std::mutex> lk(g_replay_mu);
      g_replay_cv.wait_for(lk, std::chrono::milliseconds(1500), [] {
        return g_replay_first_present.load(std::memory_order_acquire);
      });
    }
    const char* wu_env = getenv("SHRINE_REPLAY_WARMUP_MS");
    int warmup_ms = (wu_env && wu_env[0]) ? atoi(wu_env) : 300;
    if (warmup_ms > 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(warmup_ms));

    uint64_t base_ns = ax_diag_now_ns();
    float cur_x = 0.0f, cur_y = 0.0f;
    SDL_MouseButtonFlags btn_mask = 0;
    std::vector<std::unique_ptr<std::string>> text_keepalive;
    text_keepalive.reserve(256);
    uint64_t ev_id = 0;
    uint32_t wid = g_replay_win_id.load(std::memory_order_acquire);

    for (const auto& rc : cmds) {
      uint64_t intended_ns = base_ns + (uint64_t)(rc.t_ms * 1000000.0);
      for (;;) {
        uint64_t now = ax_diag_now_ns();
        if (now >= intended_ns)
          break;
        uint64_t rem = intended_ns - now;
        if (rem > 500000ULL) {
          std::this_thread::sleep_for(
              std::chrono::nanoseconds(rem - 350000ULL));
        } else {
          std::this_thread::yield();
        }
      }
      uint64_t push_mono = ax_diag_now_ns();
      uint64_t push_sdl = SDL_GetTicksNS();
      ++ev_id;
      SDL_Event ev{};
      uint32_t enc_x = (uint32_t)(int32_t)std::lround(rc.a);
      uint32_t enc_y = (uint32_t)(int32_t)std::lround(rc.b);
      if (rc.kind == "down") {
        ev.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        ev.button.timestamp = push_sdl;
        ev.button.windowID = wid;
        ev.button.which = 1;
        uint8_t b = rc.c > 0 ? (uint8_t)rc.c : 1u;
        ev.button.button = b;
        ev.button.down = true;
        ev.button.clicks = 1;
        ev.button.x = (float)rc.a;
        ev.button.y = (float)rc.b;
        cur_x = ev.button.x;
        cur_y = ev.button.y;
        btn_mask |= SDL_BUTTON_MASK(b);
      } else if (rc.kind == "up") {
        ev.type = SDL_EVENT_MOUSE_BUTTON_UP;
        ev.button.timestamp = push_sdl;
        ev.button.windowID = wid;
        ev.button.which = 1;
        uint8_t b = rc.c > 0 ? (uint8_t)rc.c : 1u;
        ev.button.button = b;
        ev.button.down = false;
        ev.button.clicks = 1;
        ev.button.x = (float)rc.a;
        ev.button.y = (float)rc.b;
        cur_x = ev.button.x;
        cur_y = ev.button.y;
        btn_mask &= ~SDL_BUTTON_MASK(b);
      } else if (rc.kind == "move") {
        ev.type = SDL_EVENT_MOUSE_MOTION;
        ev.motion.timestamp = push_sdl;
        ev.motion.windowID = wid;
        ev.motion.which = 1;
        ev.motion.state = btn_mask;
        ev.motion.x = (float)rc.a;
        ev.motion.y = (float)rc.b;
        ev.motion.xrel = ev.motion.x - cur_x;
        ev.motion.yrel = ev.motion.y - cur_y;
        cur_x = ev.motion.x;
        cur_y = ev.motion.y;
      } else if (rc.kind == "key_down" || rc.kind == "key_up") {
        bool down = (rc.kind == "key_down");
        ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        ev.key.timestamp = push_sdl;
        ev.key.windowID = wid;
        ev.key.scancode = (SDL_Scancode)(int)rc.a;
        ev.key.mod = (SDL_Keymod)(uint16_t)(int)rc.b;
        ev.key.key = (SDL_Keycode)rc.c;
        ev.key.down = down;
        ev.key.repeat = false;
      } else if (rc.kind == "text") {
        ev.type = SDL_EVENT_TEXT_INPUT;
        ev.text.timestamp = push_sdl;
        ev.text.windowID = wid;
        text_keepalive.push_back(std::make_unique<std::string>(rc.text));
        ev.text.text = text_keepalive.back()->c_str();
      } else if (rc.kind == "wheel") {
        ev.type = SDL_EVENT_MOUSE_WHEEL;
        ev.wheel.timestamp = push_sdl;
        ev.wheel.windowID = wid;
        ev.wheel.which = 1;
        ev.wheel.x = (float)rc.c / 100.0f;
        ev.wheel.y = rc.text.empty() ? -2.0f : (float)std::stod(rc.text);
        ev.wheel.mouse_x = (float)rc.a;
        ev.wheel.mouse_y = (float)rc.b;
        ev.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
      } else if (rc.kind == "quit") {
        ev.type = SDL_EVENT_QUIT;
        ev.quit.timestamp = push_sdl;
      } else {
        continue;
      }
      if (ax_diag_enabled()) {
        ax_diag_emit_at(push_mono, AX_DCAT_INPUT, AX_DK_REPLAY_PUSH,
                        AX_DPH_INSTANT, ev_id, intended_ns, (uint64_t)ev.type,
                        ((uint64_t)enc_x << 32) | (uint64_t)enc_y);
      }
      SDL_PushEvent(&ev);
    }
  }).detach();
}
bool os_main_thread() {
#ifdef __APPLE__
  return pthread_main_np() != 0;
#else
  return SDL_IsMainThread();
#endif
}
#if defined(__APPLE__) && !TARGET_OS_IPHONE
struct MacProMotionLink {
  void* dl = nullptr;
  void* target = nullptr;
};
struct ShrineCAFrameRateRange {
  float minimum;
  float maximum;
  float preferred;
};
static void shrine_on_display_link(void* self, void* cmd, void* link) {
  (void)self;
  (void)cmd;
  (void)link;
}
static MacProMotionLink mac_attach_promotion_link(SDL_Window* win,
                                                  void* metal_layer) {
  MacProMotionLink out{};
  if (!win)
    return out;
  using GetClassFn = void* (*)(const char*);
  using RegSelFn = void* (*)(const char*);
  using AllocClassFn = void* (*)(void*, const char*, size_t);
  using AddMethodFn = bool (*)(void*, void*, void*, const char*);
  using RegClassFn = void (*)(void*);
  auto fn_getClass =
      reinterpret_cast<GetClassFn>(dlsym(RTLD_DEFAULT, "objc_getClass"));
  auto fn_sel =
      reinterpret_cast<RegSelFn>(dlsym(RTLD_DEFAULT, "sel_registerName"));
  void* raw_msgSend = dlsym(RTLD_DEFAULT, "objc_msgSend");
  if (!fn_getClass || !fn_sel || !raw_msgSend)
    return out;

  auto msg_id0 = reinterpret_cast<void* (*)(void*, void*)>(raw_msgSend);
  auto msg_bool1 =
      reinterpret_cast<signed char (*)(void*, void*, void*)>(raw_msgSend);
  auto msg_void0 = reinterpret_cast<void (*)(void*, void*)>(raw_msgSend);
  auto msg_void_bool =
      reinterpret_cast<void (*)(void*, void*, signed char)>(raw_msgSend);

  /* Optional diagnostic override: SHRINE_METAL_DISPLAY_SYNC=0 disables
   * CAMetalLayer displaySyncEnabled to isolate vsync blocking. Default leaves
   * displaySyncEnabled untouched (YES). */
  if (metal_layer) {
    const char* ds_env = std::getenv("SHRINE_METAL_DISPLAY_SYNC");
    if (ds_env && ds_env[0] == '0') {
      void* sel_setDS = fn_sel("setDisplaySyncEnabled:");
      void* sel_resp = fn_sel("respondsToSelector:");
      if (msg_bool1(metal_layer, sel_resp, sel_setDS))
        msg_void_bool(metal_layer, sel_setDS, 0);
    }
  }

  /* Attach a macOS 14+ NSWindow CADisplayLink requesting 120 Hz ProMotion so
   * WindowServer ramps adaptive refresh from its 60 Hz idle floor to 120 Hz. */
  void* nswin =
      SDL_GetPointerProperty(SDL_GetWindowProperties(win),
                             SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
  if (!nswin)
    return out;

  void* sel_resp = fn_sel("respondsToSelector:");
  void* sel_dl = fn_sel("displayLinkWithTarget:selector:");
  if (!msg_bool1(nswin, sel_resp, sel_dl))
    return out;

  static std::once_flag cls_once;
  static void* target_cls = nullptr;
  void* sel_tick = fn_sel("onDisplayLink:");
  std::call_once(cls_once, [&] {
    void* existing = fn_getClass("ShrineProMotionTarget");
    if (existing) {
      target_cls = existing;
      return;
    }
    auto fn_allocCls = reinterpret_cast<AllocClassFn>(
        dlsym(RTLD_DEFAULT, "objc_allocateClassPair"));
    auto fn_addMeth =
        reinterpret_cast<AddMethodFn>(dlsym(RTLD_DEFAULT, "class_addMethod"));
    auto fn_regCls = reinterpret_cast<RegClassFn>(
        dlsym(RTLD_DEFAULT, "objc_registerClassPair"));
    void* ns_obj = fn_getClass("NSObject");
    if (!fn_allocCls || !fn_addMeth || !fn_regCls || !ns_obj)
      return;
    void* cls = fn_allocCls(ns_obj, "ShrineProMotionTarget", 0);
    if (!cls)
      return;
    fn_addMeth(cls, sel_tick, reinterpret_cast<void*>(&shrine_on_display_link),
               "v@:@");
    fn_regCls(cls);
    target_cls = cls;
  });
  if (!target_cls)
    return out;

  void* target = msg_id0(msg_id0(target_cls, fn_sel("alloc")), fn_sel("init"));
  if (!target)
    return out;

  auto msg_dl =
      reinterpret_cast<void* (*)(void*, void*, void*, void*)>(raw_msgSend);
  void* dl = msg_dl(nswin, sel_dl, target, sel_tick);
  if (!dl) {
    msg_void0(target, fn_sel("release"));
    return out;
  }
  msg_id0(dl, fn_sel("retain"));

  void* sel_setRange = fn_sel("setPreferredFrameRateRange:");
  if (msg_bool1(dl, sel_resp, sel_setRange)) {
    auto msg_range =
        reinterpret_cast<void (*)(void*, void*, ShrineCAFrameRateRange)>(
            raw_msgSend);
    msg_range(dl, sel_setRange, ShrineCAFrameRateRange{80.0f, 120.0f, 120.0f});
  }

  void* runloop_cls = fn_getClass("NSRunLoop");
  void** common_modes_sym =
      reinterpret_cast<void**>(dlsym(RTLD_DEFAULT, "NSRunLoopCommonModes"));
  if (runloop_cls && common_modes_sym && *common_modes_sym) {
    void* main_rl = msg_id0(runloop_cls, fn_sel("mainRunLoop"));
    auto msg_addRL =
        reinterpret_cast<void (*)(void*, void*, void*, void*)>(raw_msgSend);
    msg_addRL(dl, fn_sel("addToRunLoop:forMode:"), main_rl, *common_modes_sym);
  }
  out.dl = dl;
  out.target = target;
  return out;
}
static void mac_detach_promotion_link(MacProMotionLink link) {
  if (!link.dl && !link.target)
    return;
  using RegSelFn = void* (*)(const char*);
  auto fn_sel =
      reinterpret_cast<RegSelFn>(dlsym(RTLD_DEFAULT, "sel_registerName"));
  void* raw_msgSend = dlsym(RTLD_DEFAULT, "objc_msgSend");
  if (!fn_sel || !raw_msgSend)
    return;
  auto msg_void0 = reinterpret_cast<void (*)(void*, void*)>(raw_msgSend);
  if (link.dl) {
    msg_void0(link.dl, fn_sel("invalidate"));
    msg_void0(link.dl, fn_sel("release"));
  }
  if (link.target)
    msg_void0(link.target, fn_sel("release"));
}
#endif
bool render_thread() {
  {
    std::lock_guard<std::mutex> g(g_render_thread_mu);
    if (g_render_thread_set)
      return std::this_thread::get_id() == g_render_thread_id;
  }
  return os_main_thread();
}
#if defined(__APPLE__) && !TARGET_OS_IPHONE
template <class Fn> void run_on_os_main(Fn&& fn) {
  if (os_main_thread()) {
    fn();
    return;
  }
  {
    std::lock_guard<std::mutex> g(g_os_main_mu);
    if (!g_os_main_active.load(std::memory_order_acquire)) {
      fn();
      return;
    }
    ++g_os_main_inflight;
  }
  struct InflightGuard {
    ~InflightGuard() {
      std::lock_guard<std::mutex> g(g_os_main_mu);
      if (--g_os_main_inflight == 0)
        g_os_main_cv.notify_all();
    }
  } inflight_guard;
  struct Trampoline {
    Fn* fn;
    std::exception_ptr ex;
  };
  bool d_on = ax_diag_enabled();
  uint64_t d_t0 = d_on ? ax_diag_now_ns() : 0;
  Trampoline tr{&fn, nullptr};
  bool ok = SDL_RunOnMainThread(
      [](void* ud) {
        auto* t = static_cast<Trampoline*>(ud);
        try {
          (*t->fn)();
        } catch (...) {
          t->ex = std::current_exception();
        }
      },
      &tr, true);
  if (d_on) {
    uint64_t d_t1 = ax_diag_now_ns();
    ax_diag_emit_at(d_t1, AX_DCAT_INPUT, AX_DK_RUN_ON_MAIN, AX_DPH_COMPLETE,
                    d_t1 - d_t0, 0, 0, 0);
  }
  if (!ok)
    throw Error(SDL_GetError());
  if (tr.ex)
    std::rethrow_exception(tr.ex);
}
#else
template <class Fn> void run_on_os_main(Fn&& fn) {
  fn();
}
#endif
P make(const char* kind, void* ptr, std::function<void()> d = {}) {
  require(ptr, "native allocation failed");
  auto p = std::make_shared<N>();
  p->kind = kind;
  p->ptr = ptr;
  p->destroy = std::move(d);
  p->session = calling_session;
  if (deferred_resources)
    deferred_resources->push_back(p);
  else
    register_resource(p);
  return p;
}
P plain(const char* kind) {
  return make(kind, (void*)1);
}
void live(const P& p) {
  require(p && !p->closed, "closed resource");
  if (auto parent = p->parent.lock())
    require((p->kind == "Timestamp" && p->ready) ||
                parent->generation == p->parent_generation,
            "stale resource generation");
}
void depend(const P& p, const P& q) {
  if (p != q && std::find(p->deps.begin(), p->deps.end(), q) == p->deps.end())
    p->deps.push_back(q);
}
bool uses(const P& p, const P& q) {
  if (!p || !q)
    return false;
  if (p == q)
    return true;
  std::unordered_set<const N*> seen;
  std::vector<const N*> stack;
  seen.insert(p.get());
  stack.push_back(p.get());
  while (!stack.empty()) {
    const N* cur = stack.back();
    stack.pop_back();
    for (const auto& d : cur->deps) {
      if (!d)
        continue;
      if (d == q)
        return true;
      if (seen.insert(d.get()).second)
        stack.push_back(d.get());
    }
  }
  return false;
}
P find_font_context(const std::vector<P>& hs) {
  std::unordered_set<const N*> seen;
  std::vector<P> stack;
  for (const auto& h : hs) {
    if (h && seen.insert(h.get()).second)
      stack.push_back(h);
  }
  while (!stack.empty()) {
    P cur = std::move(stack.back());
    stack.pop_back();
    if (cur->kind == "FontContext")
      return cur;
    for (const auto& d : cur->deps)
      if (d && seen.insert(d.get()).second)
        stack.push_back(d);
  }
  return {};
}
void retire() {
  if (!flights.empty()) {
    size_t before = flights.size();
    flights.erase(
        std::remove_if(flights.begin(), flights.end(),
                       [](const Flight& f) {
                         if (nogfx_timeline_completed_value(
                                 (nogfx_timeline_semaphore*)f.timeline->ptr) >=
                             f.value) {
                           for (auto& cmd : f.commands)
                             if (cmd && cmd->state == 3)
                               cmd->state = 4;
                           return true;
                         }
                         return false;
                       }),
        flights.end());
    if (flights.size() != before)
      weak_dirty = true;
  }
  if (!garbage.empty()) {
    garbage.clear();
    weak_dirty = true;
  }
}
bool busy(const P& p) {
  for (auto& f : flights)
    for (auto& c : f.commands)
      if (uses(c, p))
        return true;
  return false;
}
struct Ctx;
template <class T> T get(Ctx&, const V&);
template <class T> V val(const T&);
struct Ctx {
  std::vector<P> h, out;
  std::vector<std::shared_ptr<void>> allocations;
  size_t allocated = 0;
  V result;
  bool pending = false;
  bool buffer_upload = false;
  const uint8_t* buffer_bytes = nullptr;
  size_t buffer_size = 0;
  bool releasing = false;
  uintptr_t session;
  std::unique_lock<std::recursive_mutex>* lock = nullptr;
  P handle(size_t i, const char* kind = nullptr) {
    require(i < h.size(), "handle index");
    auto p = h[i];
    live(p);
    require(!kind || p->kind == kind, "wrong resource type");
    require(p->session == session, "resource belongs to another session");
    if (!releasing && p->kind != "FontResult") {
      std::unordered_set<const N*> seen;
      std::vector<const N*> stack;
      seen.insert(p.get());
      stack.push_back(p.get());
      while (!stack.empty()) {
        const N* cur = stack.back();
        stack.pop_back();
        for (const auto& d : cur->deps) {
          if (!d)
            continue;
          if (d->kind == "FontContext" || d->kind == "Device")
            require(!d->closed, "resource owner closed");
          if (seen.insert(d.get()).second)
            stack.push_back(d.get());
        }
      }
    }
    return p;
  }
  P ref(const V& v, const char* kind = nullptr) {
    if (!present(v))
      return {};
    return handle(size_t(uint(at(v, 1))), kind);
  }
  template <class T> T* alloc(size_t n) {
    require(n <= limit / sizeof(T) && n * sizeof(T) <= limit - allocated,
            "allocation limit");
    allocated += n * sizeof(T);
    auto p = std::shared_ptr<T[]>(new T[n]{});
    T* raw = p.get();
    allocations.emplace_back(p, raw);
    return raw;
  }
  void* copy(const std::vector<uint8_t>& b) {
    auto p = alloc<uint8_t>(b.size() + 1);
    if (!b.empty())
      memcpy(p, b.data(), b.size());
    return p;
  }
  const char* string(const V& v) {
    auto b = bytes(v);
    require(std::find(b.begin(), b.end(), 0) == b.end(), "embedded NUL");
    return (char*)copy(b);
  }
  template <class T> T* array(const V& v) {
    size_t n = length(v);
    auto p = alloc<T>(n);
    for (size_t i = 0; i < n; i++)
      p[i] = get<T>(*this, at(v, i));
    return p;
  }
  void output(P p) {
    out.push_back(std::move(p));
  }
  void args(const V& d, size_t n, size_t hn) {
    record(d, n, 0);
    require(h.size() == hn, "incorrect handle count");
  }
};
template <class T> const char* type_kind();
#define PTR(T, K)                                                              \
  template <> const char* type_kind<T>() {                                     \
    return K;                                                                  \
  }
PTR(nogfx_device, "Device")
PTR(nogfx_command_pool, "CommandPool")
PTR(nogfx_command_buffer, "Commands")
PTR(nogfx_texture, "Texture")
PTR(nogfx_render_view, "RenderView")
PTR(nogfx_pso, "Pso")
PTR(nogfx_timeline_semaphore, "Timeline")
PTR(nogfx_texture_descriptor_heap, "TextureDescriptors")
PTR(nogfx_sampler_descriptor_heap, "SamplerDescriptors")
#undef PTR
template <class T> T get(Ctx& c, const V& v) {
  if constexpr (std::is_pointer_v<T>) {
    using E = std::remove_cv_t<std::remove_pointer_t<T>>;
    auto p = c.ref(v);
    if (!p)
      return nullptr;
    if constexpr (std::is_void_v<E>) {
      require(p->kind == "Window", "expected Window");
      return (T)p->ptr;
    } else {
      bool compatible = p->kind == type_kind<E>();
      if constexpr (std::is_same_v<E, nogfx_render_view>)
        compatible |= p->kind == "FrameView";
      require(compatible, "wrong reference type");
      return (T)p->ptr;
    }
  } else if constexpr (std::is_same_v<T, float>) {
    uint64_t n = uint(v);
    require(n <= UINT32_MAX, "f32 overflow");
    float f = std::bit_cast<float>(uint32_t(n));
    require(std::isfinite(f), "nonfinite float");
    return f;
  } else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
    uint64_t n = uint(v);
    if constexpr (std::is_signed_v<T>) {
      require(n <=
                  uint64_t(std::numeric_limits<std::make_unsigned_t<T>>::max()),
              "signed overflow");
      int64_t x = int64_t(n >> 1);
      return T((n & 1) ? -x - 1 : x);
    } else {
      require(n <= uint64_t(std::numeric_limits<T>::max()), "integer overflow");
      return T(n);
    }
  } else {
    static_assert(sizeof(T) == 0, "missing decoder");
  }
}
template <class T> V val(const T& x) {
  if constexpr (std::is_same_v<T, float>)
    return num(std::bit_cast<uint32_t>(x));
  else if constexpr (std::is_pointer_v<T>)
    return absent();
  else if constexpr (std::is_integral_v<T> || std::is_enum_v<T>) {
    if constexpr (std::is_signed_v<T>)
      return num(x >= 0 ? uint64_t(x) * 2
                        : uint64_t(-(int64_t(x) + 1)) * 2 + 1);
    else
      return num(uint64_t(x));
  } else
    static_assert(sizeof(T) == 0, "missing encoder");
}
template <class T> V arrayval(const T* p, size_t n) {
  require(n <= 1000000, "array limit");
  std::vector<V> a;
  for (size_t i = 0; i < n; i++)
    a.push_back(val(p[i]));
  return rows(std::move(a));
}
template <> sf_bytes get<sf_bytes>(Ctx& c, const V& v) {
  auto b = bytes(v);
  return {(uint8_t*)c.copy(b), b.size()};
}
template <> V val<sf_bytes>(const sf_bytes& b) {
  return bar(b.data, b.len);
}
template <> si_text get<si_text>(Ctx& c, const V& v) {
  auto b = bytes(v);
  return {(char*)c.copy(b), b.size()};
}
template <> V val<si_text>(const si_text& b) {
  return bar(b.ptr, b.len);
}
template <> sf_optional_int get<sf_optional_int>(Ctx& c, const V& v) {
  return present(v) ? sf_optional_int{1, get<int32_t>(c, at(v, 1))}
                    : sf_optional_int{};
}
template <> V val<sf_optional_int>(const sf_optional_int& v) {
  return v.present ? some(val(v.value)) : absent();
}
#include "codecs.inc"
V input_event(const si_event& e) {
  V p;
  switch (e.kind) {
  case SI_EV_POINTER:
    p = val(e.as.pointer);
    break;
  case SI_EV_KEY:
    p = val(e.as.key);
    break;
  case SI_EV_SCROLL:
    p = val(e.as.scroll);
    break;
  case SI_EV_GESTURE:
    p = val(e.as.gesture);
    break;
  case SI_EV_TEXT:
    p = val(e.as.text);
    break;
  case SI_EV_SURFACE:
    p = val(e.as.surface);
    break;
  case SI_EV_CLIPBOARD:
    p = val(e.as.clipboard);
    break;
  default:
    throw Error("unknown input event");
  }
  return row(
      {num(1), num(e.surface), num(e.time_ns), num(e.seq), num(e.kind), p});
}
void sfcheck(sf_status s) {
  if (s != SF_OK)
    throw Error("font operation failed", unsigned(s), "font");
}
void sicheck(int s) {
  if (s != SI_OK)
    throw Error("input operation failed", unsigned(s), "input");
}
void gfcheck(nogfx_error s) {
  if (s != NOGFX_ERROR_NONE)
    throw Error(last_error.empty() ? "graphics operation failed" : last_error,
                unsigned(s), "graphics");
}
template <class T> T optional(Ctx& c, const V& v, T fallback) {
  return present(v) ? get<T>(c, at(v, 1)) : fallback;
}
size_t value_charge(const V& v) {
  size_t total = sizeof(V) + v.b.size() + v.a.size() * sizeof(V);
  for (auto& x : v.a) {
    size_t n = value_charge(x);
    if (n > SIZE_MAX - total)
      return SIZE_MAX;
    total += n;
  }
  return total;
}
void font_result(Ctx& c, sf_result* owner, V value, const char* kind,
                 size_t count, unsigned mode, P parent) {
  std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner, sf_release);
  require(mode <= 1, "invalid result mode");
  if (!mode) {
    c.result = std::move(value);
    return;
  }
  auto ctx = find_font_context({parent});
  std::weak_ptr<N> wctx = ctx;
  auto p = make("FontResult", owner, [owner, wctx] {
    if (auto fc = wctx.lock()) {
      std::lock_guard<std::mutex> g(fc->op_mu);
      sf_release(owner);
    } else {
      sf_release(owner);
    }
  });
  guard.release();
  p->size = value_charge(value);
  p->result = std::move(value);
  p->result_kind = kind;
  p->result_count = count;
  depend(p, parent);
  c.result = row({cord(kind), num(count)});
  c.output(p);
}
V dispatch(Ctx& c, const std::string& op, const V& d);
} // namespace
struct ng_handle {
  std::shared_ptr<H> h;
};
struct ng_reply {
  bool pending = false;
  unsigned status = 0;
  std::vector<uint8_t> bytes;
  std::vector<ng_handle*> handles;
  ~ng_reply() {
    for (auto h : handles)
      if (h)
        ng_handle_free(h);
  }
};
namespace {
P device(const P& p) {
  if (p->kind == "Device")
    return p;
  for (auto& d : p->deps)
    if (auto q = device(d))
      return q;
  return {};
}
void same_device(const P& p, const P& q) {
  require(device(p) && device(p) == device(q),
          "resources belong to different devices");
}
bool device_busy(const P& p) {
  return std::any_of(flights.begin(), flights.end(),
                     [&](const Flight& f) { return f.device == p; });
}
bool recorded(const P& p) {
  if (busy(p))
    return true;
  for (auto& [raw, w] : active_recording_cmds)
    if (auto q = w.lock())
      if (q->state < 3 && uses(q, p))
        return true;
  return false;
}
void close_resource(const P& p, bool stale_gen = false) {
  if (p->closed)
    return;
  if (p->kind == "Window") {
    for (auto& w : hosts)
      if (auto h = w.lock())
        if (!h->closed) {
          run_on_os_main([&] {
            std::lock_guard<std::mutex> hg(h->op_mu);
            auto s = si_sdl_surface((si_host*)h->ptr, (SDL_Window*)p->ptr);
            if (s)
              si_sdl_detach((si_host*)h->ptr, s);
          });
          h->deps.erase(std::remove(h->deps.begin(), h->deps.end(), p),
                        h->deps.end());
        }
#if defined(__APPLE__) && !TARGET_OS_IPHONE
    {
      std::vector<P> dropped;
      std::lock_guard<std::mutex> mg(g_mac_hosts_mu);
      for (auto& entry : g_mac_hosts)
        entry.windows.erase(std::remove_if(entry.windows.begin(),
                                           entry.windows.end(),
                                           [&](const std::weak_ptr<N>& ww) {
                                             auto sp = ww.lock();
                                             if (!sp)
                                               return true;
                                             if (sp == p) {
                                               dropped.push_back(std::move(sp));
                                               return true;
                                             }
                                             dropped.push_back(std::move(sp));
                                             return false;
                                           }),
                            entry.windows.end());
    }
#endif
    std::vector<P> devs_to_close;
    for (auto& [raw, w] : resources)
      if (auto d = w.lock())
        if (d->kind == "Device" && uses(d, p))
          devs_to_close.push_back(std::move(d));
    for (auto& d : devs_to_close)
      close_resource(d);
  }
#if defined(__APPLE__) && !TARGET_OS_IPHONE
  if (p->kind == "InputHost") {
    std::vector<P> dropped;
    std::lock_guard<std::mutex> mg(g_mac_hosts_mu);
    g_mac_hosts.erase(std::remove_if(g_mac_hosts.begin(), g_mac_hosts.end(),
                                     [&](const MacHostEntry& e) {
                                       auto sp = e.host.lock();
                                       if (!sp)
                                         return true;
                                       bool match = (sp == p);
                                       dropped.push_back(std::move(sp));
                                       return match;
                                     }),
                      g_mac_hosts.end());
  }
#endif
  p->closed = true;
  weak_dirty = true;
  if (p->kind == "Timeline" && !g_unsubmitted_waits.empty()) {
    bool cleared = false;
    g_unsubmitted_waits.erase(
        std::remove_if(g_unsubmitted_waits.begin(), g_unsubmitted_waits.end(),
                       [&](const PendingUnsubmittedWait& u) {
                         auto sp = u.timeline.lock();
                         if (!sp || sp == p) {
                           if (sp == p)
                             cleared = true;
                           return true;
                         }
                         return false;
                       }),
        g_unsubmitted_waits.end());
    if (cleared) {
      auto cb = g_wake_cb.load(std::memory_order_acquire);
      if (cb)
        cb();
    }
  }
  if (p->kind == "CommandPool") {
    ++p->generation;
    auto cmds = std::move(p->pool_cmds);
    p->pool_cmds.clear();
    for (auto& weak : cmds)
      if (auto child = weak.lock())
        close_resource(child, stale_gen);
  }
  if (p->kind == "Commands") {
    unregister_recording(p.get());
    clear_cmd_ready(p);
    ++p->generation;
    auto views = std::move(p->cmd_views);
    p->cmd_views.clear();
    for (auto& weak : views)
      if (auto child = weak.lock())
        close_resource(child, stale_gen);
  }
  auto ws = std::move(p->my_wrappers);
  p->my_wrappers.clear();
  for (auto& weak : ws)
    if (auto h = weak.lock())
      if (h->p == p) {
        if (stale_gen)
          h->stale = true;
        garbage.push_back(p);
        h->p.reset();
      }
}
P commands(Ctx& c, size_t i) {
  auto p = c.handle(i, "Commands");
  require(p->state < 2, "command buffer is not recording");
  return p;
}
P range(Ctx& c, size_t i) {
  auto p = c.handle(i);
  require(p->kind == "GpuRange" || p->kind == "CpuGpuRange",
          "expected GPU range");
  return p;
}
P heap_of(const P& p) {
  if (p->kind == "GpuHeap")
    return p;
  for (auto& d : p->deps)
    if (d->kind == "GpuHeap")
      return d;
  throw Error("range has no heap");
}
nogfx_gpu_range gpurange(const P& p) {
  auto heap = heap_of(p);
  return {heap->gpu.range.gpu + p->offset, p->size};
}
void* rootptr(Ctx& c, const V& v) {
  auto p = c.ref(v, "GpuRange");
  if (!p)
    return nullptr;
  require(p->offset % 16 == 0 && p->size > 0, "root alignment/size");
  return gpurange(p).gpu;
}
void validate_texture(const nogfx_texture_desc& d) {
  require(d.type <= NOGFX_TEXTURE_TYPE_CUBE_ARRAY &&
              d.format < NOGFX_FORMAT_UNDEFINED && d.extent.x && d.extent.y &&
              d.extent.z && d.extent.x <= 65536 && d.extent.y <= 65536 &&
              d.extent.z <= 65536 && d.mip_levels && d.mip_levels <= 17 &&
              d.layer_count && d.layer_count <= 65536,
          "invalid texture descriptor");
}
void sync_linux_window_extent(const P& dev) {
#if defined(__linux__)
  if (!dev)
    return;
  for (const auto& dep : dev->deps) {
    if (dep && dep->kind == "Window" && !dep->closed && dep->ptr &&
        !dep->deps.empty() && dep->deps[0] &&
        dep->deps[0]->kind == "LinuxWindow" && dep->deps[0]->ptr) {
      int pw = 0, ph = 0;
      SDL_GetWindowSizeInPixels((SDL_Window*)dep->ptr, &pw, &ph);
      auto* lw = (nogfx_linux_window*)dep->deps[0]->ptr;
      lw->extent.x = pw > 0 ? uint32_t(pw) : 0u;
      lw->extent.y = ph > 0 ? uint32_t(ph) : 0u;
      break;
    }
  }
#else
  (void)dev;
#endif
}
void validate_pipeline(const nogfx_shader_stage& s) {
  require(s.code && s.code_size && s.code_size <= limit && s.entry_point &&
              *s.entry_point,
          "invalid shader stage");
  if (nogfx_get_backend() == NOGFX_BACKEND_VULKAN)
    require(s.code_size % 4 == 0, "SPIR-V length");
}
void validate_pipeline(const nogfx_graphics_pso_desc& d) {
  require(d.color_target_count <= 8, "color target limit");
  validate_pipeline(d.vertex);
  if (d.fragment.code_size)
    validate_pipeline(d.fragment);
}
void validate_pipeline(const nogfx_mesh_pso_desc& d) {
  require(d.color_target_count <= 8, "color target limit");
  validate_pipeline(d.mesh);
  if (d.task.code_size)
    validate_pipeline(d.task);
  if (d.fragment.code_size)
    validate_pipeline(d.fragment);
}
void validate_copy(const P& t, const P& r, const nogfx_texture_copy_desc& d) {
  require(d.mip_level < t->texture.mip_levels, "copy mip");
  uint64_t x = std::max(1u, t->texture.extent.x >> d.mip_level),
           y = std::max(1u, t->texture.extent.y >> d.mip_level),
           z = std::max(1u, t->texture.extent.z >> d.mip_level);
  require(d.offset.x <= x && d.offset.y <= y && d.offset.z <= z, "copy offset");
  uint64_t w = d.extent.x ? d.extent.x : x - d.offset.x,
           hh = d.extent.y ? d.extent.y : y - d.offset.y,
           dd = d.extent.z ? d.extent.z : z - d.offset.z;
  require(w && hh && dd && w <= x - d.offset.x && hh <= y - d.offset.y &&
              dd <= z - d.offset.z,
          "copy extent");
  require(d.base_slice < t->texture.layer_count, "copy layer");
  uint64_t slices =
      d.slice_count ? d.slice_count : t->texture.layer_count - d.base_slice;
  require(slices <= t->texture.layer_count - d.base_slice, "copy layers");
  auto f = nogfx_get_texture_format_info(t->texture.format);
  require(f.block_extent.x && f.block_extent.y, "format block");
  uint64_t rowbytes =
      ((w + f.block_extent.x - 1) / f.block_extent.x) * f.bytes_per_block;
  uint64_t pitch = d.row_pitch_bytes ? d.row_pitch_bytes : rowbytes,
           rowsn = (hh + f.block_extent.y - 1) / f.block_extent.y;
  require(pitch >= rowbytes && pitch <= r->size, "row pitch");
  require(rowsn <= UINT64_MAX / pitch, "copy overflow");
  uint64_t plane = pitch * rowsn;
  uint64_t stride = d.slice_pitch_bytes ? d.slice_pitch_bytes : plane;
  require(stride >= plane && dd <= UINT64_MAX / slices, "slice pitch");
  uint64_t n = dd * slices;
  require(n && stride <= UINT64_MAX / n &&
              stride * (n - 1) + pitch * (rowsn - 1) + rowbytes <= r->size,
          "copy range too small");
}
Flight prepare_submit(Ctx& c, const P& dev, const nogfx_submit_desc& d,
                      uint32_t queue, bool present_frame) {
  require(d.command_count && d.command_count <= 1024 && d.wait_count <= 1024 &&
              d.completion.semaphore,
          "invalid submission");
  require(queue < nogfx_get_device_caps((nogfx_device*)dev->ptr)->queue_count,
          "queue index");
  Flight f{dev, {}, d.completion.value, {}};
  for (auto& h : c.h)
    if (h->kind == "Timeline" && h->ptr == d.completion.semaphore)
      f.timeline = h;
  require(bool(f.timeline), "completion timeline");
  same_device(dev, f.timeline);
  require(d.completion.value > f.timeline->value,
          "completion value must increase");
  bool acquired = false;
  for (size_t i = 0; i < d.command_count; i++) {
    P cmd;
    for (auto& h : c.h)
      if (h->kind == "Commands" && h->ptr == d.commands[i])
        cmd = h;
    require(cmd && cmd->state == 2 && !busy(cmd) && cmd->value == queue,
            "invalid submitted command buffer");
    same_device(dev, cmd);
    require(std::find(f.commands.begin(), f.commands.end(), cmd) ==
                f.commands.end(),
            "duplicate command");
    acquired |= cmd->ready;
    f.commands.push_back(cmd);
  }
  require(acquired == present_frame,
          "acquired frame requires submit and present");
  for (size_t i = 0; i < d.wait_count; i++) {
    P sem;
    for (auto& h : c.h)
      if (h->kind == "Timeline" && h->ptr == d.waits[i].semaphore)
        sem = h;
    require(bool(sem), "wait timeline");
    same_device(dev, sem);
    for (auto& cmd : f.commands)
      depend(cmd, sem);
  }
  f.timeline->value = d.completion.value;
  for (auto& cmd : f.commands) {
    depend(cmd, f.timeline);
    unregister_recording(cmd.get());
    if (cmd->ready) {
      ++cmd->generation;
      clear_cmd_ready(cmd);
    }
    cmd->state = 3;
  }
  return f;
}
void indirect_bounds(const P& r, uint64_t count, uint64_t stride,
                     uint64_t command_size) {
  require(r->offset % 4 == 0, "indirect buffer alignment");
  require(!count || (stride >= command_size && stride % 4 == 0 &&
                     count - 1 <= UINT64_MAX / stride &&
                     stride * (count - 1) <= r->size &&
                     command_size <= r->size - stride * (count - 1)),
          "indirect buffer bounds");
}
struct OwnedEvent {
  SDL_Event e{};
  std::vector<std::string> strings;
  std::vector<const char*> pointers;
};
std::shared_ptr<OwnedEvent> copy_event(const SDL_Event& e) {
  auto o = std::make_shared<OwnedEvent>();
  o->e = e;
  auto str = [&](const char* s) { o->strings.emplace_back(s ? s : ""); };
  switch (e.type) {
  case SDL_EVENT_TEXT_INPUT:
    str(e.text.text);
    o->e.text.text = o->strings[0].c_str();
    break;
  case SDL_EVENT_TEXT_EDITING:
    str(e.edit.text);
    o->e.edit.text = o->strings[0].c_str();
    break;
  case SDL_EVENT_TEXT_EDITING_CANDIDATES:
    for (int i = 0; i < e.edit_candidates.num_candidates; i++)
      str(e.edit_candidates.candidates[i]);
    for (auto& s : o->strings)
      o->pointers.push_back(s.c_str());
    o->e.edit_candidates.candidates = o->pointers.data();
    break;
  case SDL_EVENT_DROP_FILE:
  case SDL_EVENT_DROP_TEXT:
  case SDL_EVENT_DROP_BEGIN:
  case SDL_EVENT_DROP_COMPLETE:
  case SDL_EVENT_DROP_POSITION:
    str(e.drop.source);
    str(e.drop.data);
    o->e.drop.source = o->strings[0].c_str();
    o->e.drop.data = o->strings[1].c_str();
    break;
  case SDL_EVENT_CLIPBOARD_UPDATE:
    for (int i = 0; i < e.clipboard.num_mime_types; i++)
      str(e.clipboard.mime_types[i]);
    for (auto& s : o->strings)
      o->pointers.push_back(s.c_str());
    o->e.clipboard.mime_types = o->pointers.data();
    break;
  default:
    break; // SDL private events remain opaque and are fed only on the UI
           // thread.
  }
  return o;
}
void surface(P h, uint64_t s) {
  std::lock_guard<std::mutex> hg(h->op_mu);
  require(si_sdl_window((si_host*)h->ptr, s) != nullptr, "unknown surface");
}
void sdl_init() {
  require(render_thread(), "SDL requires the process UI thread");
  run_on_os_main([] {
    if (!(SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO))
      require(SDL_InitSubSystem(SDL_INIT_VIDEO), SDL_GetError());
  });
}
static bool si_has_ready_events(const P& h) {
  auto* host = (si_host*)h->ptr;
  if (!host)
    return false;
  /* Never disturb an already checked-out non-empty InputPoll batch. */
  if (h->ready && h->size != 0)
    return true;
  si_batch b = si_poll(host);
  bool has = b.count != 0;
  if (has) {
    /* Release the checkout with count=0 so h->batch_out returns to false and
     * subsequent si_sdl_feed() events merge into the next InputPoll() batch
     * in strict order without stalling behind a prematurely frozen batch. */
    si_consume(host, 0);
  }
  return has;
}
void input_pump() {
#if defined(__APPLE__) && TARGET_OS_IPHONE
  /* UIKit pushes touch/scroll/text events directly into si_host::queue and
   * wakes the executor via er_gfx_wake(); SDL_PeepEvents is a no-op shim. */
  return;
#endif
#if defined(__APPLE__) && !TARGET_OS_IPHONE
  /* In macOS split-thread mode, the OS main thread pumps SDL/AppKit directly
   * into active si_host queues and wakes the render executor via er_gfx_wake().
   */
  if (g_os_main_active.load(std::memory_order_acquire))
    return;
#endif
  bool managed = false;
  for (auto& w : hosts)
    if (auto p = w.lock())
      if (!p->closed && !p->manual) {
        managed = true;
        std::lock_guard<std::mutex> hg(p->op_mu);
        (void)si_has_ready_events(p);
      }
  if (managed) {
    SDL_Event quit;
    while (SDL_PeepEvents(&quit, 1, SDL_GETEVENT, SDL_EVENT_QUIT,
                          SDL_EVENT_QUIT) > 0) {
      for (auto& w : hosts)
        if (auto h = w.lock())
          if (!h->closed && !h->manual)
            for (auto& window : h->deps)
              if (window->kind == "Window" && !window->closed) {
                SDL_Event close{};
                close.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
                close.window.timestamp = SDL_GetTicksNS();
                close.window.windowID =
                    SDL_GetWindowID((SDL_Window*)window->ptr);
                si_sdl_feed((si_host*)h->ptr, &close);
              }
    }
  }
}
#include "stroke.inc"
#include "unicode.inc"
V dispatch(Ctx& c, const std::string& op, const V& d) {
  if (op == "GfxCreateGpuHeap" && nogfx_get_backend() == NOGFX_BACKEND_METAL) {
    c.args(d, 2, 1);
    auto target = c.handle(0, "Device");
    size_t heaps = 0;
    // The pinned Metal backend has a 64-entry BufferAddressMap. Closed heaps
    // retained by ranges or submissions still occupy a slot until destroyed.
    for (auto& [raw, weak] : resources)
      if (auto p = weak.lock())
        if (p->kind == "GpuHeap" && device(p) == target)
          ++heaps;
    require(heaps < 64, "Metal device GPU heap limit (64)");
  }
  if (op == "TextAnalyze")
    return analyze_text(c, d);
  if (op == "FontStrokePath")
    return stroke_path(c, d);
  if (op == "FontEncodeGlyphs") {
    c.args(d, 3, 1);
    auto p = c.handle(0, "Font");
    unsigned mode = get<unsigned>(c, at(d, 2));
    require(mode <= 1, "result mode");
    if (mode == 0) {
      auto input = get<sf_encode_options>(c, at(d, 0));
      size_t gcount = length(at(d, 1));
      const sf_gid* gids = c.array<sf_gid>(at(d, 1));
      sf_font* font = (sf_font*)p->ptr;
      uint64_t opt_key = (uint64_t(input.kind) << 32) | uint64_t(input.palette);
      auto cache_it = p->glyph_cache.find(opt_key);
      bool has_encoding =
          cache_it != p->glyph_cache.end() && cache_it->second.has_encoding;
      std::vector<sf_gid> missing;
      if (!has_encoding || gcount > 0) {
        std::unordered_map<uint32_t, bool> seen_missing;
        for (size_t i = 0; i < gcount; ++i) {
          uint32_t gid = gids[i];
          if ((cache_it == p->glyph_cache.end() ||
               cache_it->second.glyphs.find(gid) ==
                   cache_it->second.glyphs.end()) &&
              seen_missing.emplace(gid, true).second)
            missing.push_back(gid);
        }
      }
      if (!has_encoding || !missing.empty()) {
        sf_result* owner = nullptr;
        const sf_encoded_run* out = nullptr;
        sf_gid dummy_gid = 0;
        const sf_gid* miss_ptr = missing.empty() ? &dummy_gid : missing.data();
        sfcheck(sf_encode_glyphs(font, &input, miss_ptr, missing.size(), &owner,
                                 &out));
        std::unique_ptr<sf_result, decltype(&sf_release)> guard(owner,
                                                                sf_release);
        if (p->glyph_cache_entries + out->count > kFontGlyphCacheMaxEntries) {
          p->glyph_cache.clear();
          p->glyph_cache_entries = 0;
          p->size = 0;
        }
        auto& fc = p->glyph_cache[opt_key];
        if (!fc.has_encoding) {
          fc.encoding_info = val(out->encoding);
          fc.has_encoding = true;
          size_t add = value_charge(fc.encoding_info);
          p->size = add > UINT64_MAX - p->size ? UINT64_MAX : p->size + add;
        }
        for (size_t i = 0; i < out->count; ++i) {
          uint32_t gid = out->items[i].glyph;
          V encoded_item = val(out->items[i]);
          size_t add = value_charge(encoded_item);
          auto [ins_it, inserted] =
              fc.glyphs.emplace(gid, std::move(encoded_item));
          if (inserted) {
            ++p->glyph_cache_entries;
            p->size = add > UINT64_MAX - p->size ? UINT64_MAX : p->size + add;
          }
        }
      }
      auto& fc = p->glyph_cache.at(opt_key);
      std::vector<V> items;
      items.reserve(gcount);
      for (size_t i = 0; i < gcount; ++i) {
        auto it = fc.glyphs.find(gids[i]);
        require(it != fc.glyphs.end(), "missing cached glyph");
        items.push_back(it->second);
      }
      V items_v;
      items_v.isrow = true;
      items_v.a = std::move(items);
      c.result = row({num(1), fc.encoding_info, std::move(items_v)});
      return c.result;
    }
  }
  if (op == "InputNow") {
    c.args(d, 0, 0);
    return num(SDL_GetTicksNS());
  }
  if (op == "InputWait") {
    c.args(d, 1, 1);
    auto h = c.handle(0, "InputHost");
    auto ms = get<uint32_t>(c, at(d, 0));
    require(ms <= 60000, "input wait limit");
    auto now = SDL_GetTicksNS();
    uint64_t& deadline = h->wait_deadlines[c.session];
    bool first_wait = (deadline == 0);
    if (first_wait) {
      deadline = now + uint64_t(ms) * 1000000;
      if (ax_diag_enabled())
        ax_diag_emit(AX_DCAT_INPUT, AX_DK_INPUT_WAIT_B, AX_DPH_BEGIN, ms, 0, 0,
                     0);
    }
    bool events = false;
    {
      std::lock_guard<std::mutex> hg(h->op_mu);
      events = si_has_ready_events(h);
    }
    c.pending = !events && now < deadline;
    if (!c.pending) {
      h->wait_deadlines.erase(c.session);
      if (ax_diag_enabled())
        ax_diag_emit(AX_DCAT_INPUT, AX_DK_INPUT_WAIT_E, AX_DPH_END,
                     events ? 1u : 0u, first_wait ? 0u : 1u, ms, 0);
    }
    return num(events);
  }
  if (op == "GfxResourceStats") {
    c.args(d, 0, 0);
    uint64_t objects = 0, bytes = 0, pending = 0;
    for (auto& [raw, weak] : resources)
      if (auto p = weak.lock())
        if (p->session == c.session) {
          ++objects;
          if (p->kind == "GpuHeap" || p->kind == "TextureHeap")
            bytes += p->size;
        }
    for (auto& flight : flights)
      if (flight.device->session == c.session)
        ++pending;
    return row({num(objects), num(bytes), num(pending)});
  }
#include "dispatch.inc"
  if (op == "GfxSetErrorCallback") {
    c.args(d, 1, 0);
    bool enabled = get<bool>(c, at(d, 0));
    muted.erase(std::remove(muted.begin(), muted.end(), c.session),
                muted.end());
    if (!enabled)
      muted.push_back(c.session);
  } else if (op == "GfxPollErrors") {
    c.args(d, 1, 0);
    size_t n = get<size_t>(c, at(d, 0));
    require(n <= 4096, "diagnostic limit");
    std::vector<V> out;
    for (auto i = diagnostics.begin();
         i != diagnostics.end() && out.size() < n;)
      if (i->first == c.session) {
        out.push_back(i->second);
        i = diagnostics.erase(i);
      } else
        ++i;
    c.result = rows(std::move(out));
  } else if (op == "GfxGpuHeapRange" || op == "GfxGpuHeapCpuRange" ||
             op == "GfxGpuRangeOf" || op == "GfxRangeSlice") {
    c.args(d, op == "GfxRangeSlice" ? 2 : 0, 1);
    auto p = c.handle(0);
    bool slice = op == "GfxRangeSlice";
    bool cpu =
        op == "GfxGpuHeapCpuRange" || (slice && p->kind == "CpuGpuRange");
    require(slice ? (p->kind == "GpuRange" || p->kind == "CpuGpuRange")
                  : (op == "GfxGpuRangeOf" ? p->kind == "CpuGpuRange"
                                           : p->kind == "GpuHeap"),
            "range source type");
    auto heap = heap_of(p);
    require(!cpu || heap->gpu.range.cpu, "GPU heap has no CPU mapping");
    uint64_t offset = slice ? get<uint64_t>(c, at(d, 0)) : 0,
             n = slice ? get<uint64_t>(c, at(d, 1)) : p->size;
    require(offset <= p->size && n <= p->size - offset, "range bounds");
    auto q = plain(cpu ? "CpuGpuRange" : "GpuRange");
    q->offset = p->offset + offset;
    q->size = n;
    q->memory = heap->memory;
    depend(q, heap);
    c.output(q);
  } else if (op == "GfxRangeInfo") {
    c.args(d, 0, 1);
    auto p = range(c, 0);
    c.result = row({num(p->offset), num(p->size), num(p->memory)});
  } else if (op == "GfxUploadBuffer" || op == "GfxUploadBufferRelocated") {
    bool reloc = op == "GfxUploadBufferRelocated";
    record(d, reloc ? 4 : 3, 0);
    require(c.buffer_upload && c.h.size() >= 2 && (reloc || c.h.size() == 2),
            "buffer upload handles");
    auto p = c.handle(0, "CpuGpuRange"), heap = heap_of(p);
    require(!recorded(heap),
            "CPU access conflicts with recorded or in-flight GPU work");
    size_t off = get<size_t>(c, at(d, 0)), n = get<size_t>(c, at(d, 2));
    require(n == c.buffer_size && off <= p->size && n <= p->size - off,
            "CPU range bounds");
    struct Patch {
      size_t offset;
      void* address;
    };
    std::vector<Patch> patches;
    std::vector<P> refs;
    if (reloc) {
      length(at(d, 3));
      for (auto& r : at(d, 3).a) {
        record(r, 2, 0);
        size_t pos = get<size_t>(c, at(r, 0));
        auto q = c.handle(get<size_t>(c, at(r, 1)), "GpuRange");
        same_device(p, q);
        require(pos % alignof(void*) == 0 && pos <= n &&
                    sizeof(void*) <= n - pos &&
                    (p->offset + off + pos) % alignof(void*) == 0,
                "relocation bounds/alignment");
        patches.push_back({pos, gpurange(q).gpu});
        if (heap_of(q) != heap) {
          require(!uses(q, heap), "cyclic cross-heap relocation");
          refs.push_back(q);
        }
      }
    }
    std::sort(patches.begin(), patches.end(),
              [](auto& a, auto& b) { return a.offset < b.offset; });
    for (size_t i = 1; i < patches.size(); i++)
      require(patches[i].offset - patches[i - 1].offset >= sizeof(void*),
              "overlapping relocations");
    // All validation and fallible bookkeeping allocations precede mutation.
    heap->deps.reserve(heap->deps.size() + refs.size());
    auto dest = heap->gpu.range.cpu + p->offset + off;
    uint64_t u_t0 = ax_diag_enabled() ? ax_diag_now_ns() : 0;
    if (n)
      memcpy(dest, c.buffer_bytes, n);
    for (auto& patch : patches)
      memcpy(dest + patch.offset, &patch.address, sizeof(void*));
    for (auto& q : refs)
      depend(heap, q);
    if (u_t0) {
      uint64_t u_t1 = ax_diag_now_ns();
      ax_diag_emit_at(u_t1, AX_DCAT_GPU, AX_DK_GFX_UPLOAD, AX_DPH_COMPLETE,
                      u_t1 - u_t0, (uint64_t)n, (uint64_t)patches.size(),
                      reloc ? 2u : 1u);
    }
  } else if (op == "GfxUploadBufferBatch") {
    record(d, 1, 0);
    require(c.buffer_upload && c.h.size() == 2, "buffer batch handles");
    auto p = c.handle(0, "CpuGpuRange"), heap = heap_of(p);
    require(!recorded(heap),
            "CPU access conflicts with recorded or in-flight GPU work");
    const auto& ranges = at(d, 0);
    size_t nr = length(ranges);
    struct CopySpan {
      size_t dst_off;
      size_t src_off;
      size_t len;
    };
    std::vector<CopySpan> spans;
    spans.reserve(nr);
    for (size_t i = 0; i < nr; ++i) {
      const auto& r = at(ranges, i);
      record(r, 3, 0);
      size_t dst_off = get<size_t>(c, at(r, 0));
      size_t src_off = get<size_t>(c, at(r, 1));
      size_t len = get<size_t>(c, at(r, 2));
      require(dst_off <= p->size && len <= p->size - dst_off &&
                  src_off <= c.buffer_size && len <= c.buffer_size - src_off,
              "buffer batch range bounds");
      spans.push_back({dst_off, src_off, len});
    }
    auto dest = heap->gpu.range.cpu + p->offset;
    uint64_t ub_t0 = ax_diag_enabled() ? ax_diag_now_ns() : 0;
    size_t ub_bytes = 0;
    for (const auto& s : spans) {
      if (s.len) {
        memcpy(dest + s.dst_off, c.buffer_bytes + s.src_off, s.len);
        ub_bytes += s.len;
      }
    }
    if (ub_t0) {
      uint64_t ub_t1 = ax_diag_now_ns();
      ax_diag_emit_at(ub_t1, AX_DCAT_GPU, AX_DK_GFX_UPLOAD, AX_DPH_COMPLETE,
                      ub_t1 - ub_t0, (uint64_t)ub_bytes, (uint64_t)spans.size(),
                      3u);
    }
  } else if (op == "GfxUpload" || op == "GfxUploadRelocated" ||
             op == "GfxReadback") {
    bool reloc = op == "GfxUploadRelocated", read = op == "GfxReadback";
    record(d, reloc ? 3 : 2, 0);
    require(c.h.size() > 0 && (reloc || c.h.size() == 1), "handle count");
    auto p = c.handle(0, "CpuGpuRange"), heap = heap_of(p);
    require(!(read ? busy(heap) : recorded(heap)),
            "CPU access conflicts with recorded or in-flight GPU work");
    uint64_t off = get<uint64_t>(c, at(d, 0));
    auto b = read ? std::vector<uint8_t>{} : bytes(at(d, 1));
    uint64_t n = read ? get<uint64_t>(c, at(d, 1)) : b.size();
    require(n < limit && off <= p->size && n <= p->size - off,
            "CPU range bounds");
    auto dest = heap->gpu.range.cpu + p->offset + off;
    std::vector<P> refs;
    struct Patch {
      size_t offset;
      void* address;
    };
    std::vector<Patch> patches;
    if (reloc) {
      length(at(d, 2));
      for (auto& r : at(d, 2).a) {
        record(r, 2, 0);
        size_t atbyte = get<size_t>(c, at(r, 0));
        auto q = c.handle(get<size_t>(c, at(r, 1)), "GpuRange");
        same_device(p, q);
        require(atbyte % alignof(void*) == 0 && atbyte <= b.size() &&
                    sizeof(void*) <= b.size() - atbyte &&
                    (p->offset + off + atbyte) % alignof(void*) == 0,
                "relocation bounds/alignment");
        patches.push_back({atbyte, gpurange(q).gpu});
        if (heap_of(q) != heap) {
          require(!uses(q, heap), "cyclic cross-heap relocation");
          refs.push_back(q);
        }
      }
      std::sort(patches.begin(), patches.end(),
                [](auto& a, auto& bb) { return a.offset < bb.offset; });
      for (size_t i = 1; i < patches.size(); i++)
        require(patches[i].offset - patches[i - 1].offset >= sizeof(void*),
                "overlapping relocations");
      for (auto& patch : patches)
        memcpy(b.data() + patch.offset, &patch.address, sizeof(void*));
    }
    if (read) {
      uint64_t rb_t0 = ax_diag_enabled() ? ax_diag_now_ns() : 0;
      c.result = bar(dest, size_t(n));
      if (rb_t0) {
        uint64_t rb_t1 = ax_diag_now_ns();
        ax_diag_emit_at(rb_t1, AX_DCAT_GPU, AX_DK_GFX_READBACK, AX_DPH_COMPLETE,
                        rb_t1 - rb_t0, n, 0, 0);
      }
    } else {
      heap->deps.reserve(heap->deps.size() + refs.size());
      if (n)
        memcpy(dest, b.data(), size_t(n));
      for (auto& q : refs)
        depend(heap, q);
    }
  } else if (op == "GfxTimestampValue") {
    c.args(d, 0, 1);
    auto p = c.handle(0, "Timestamp");
    require(p->ready, "timestamps not read");
    c.result = num(p->value);
  } else if (op == "GfxRelease") {
    c.args(d, 0, 1);
    auto p = c.handle(0);
    require(p->kind == "GpuRange" || p->kind == "CpuGpuRange" ||
                p->kind == "Timestamp",
            "release type");
    close_resource(p);
  } else if (op == "InputOpenWindow") {
    c.args(d, 4, 0);
    sdl_init();
    const char* title = c.string(at(d, 0));
    int w = int(get<uint32_t>(c, at(d, 1))),
        h = int(get<uint32_t>(c, at(d, 2)));
    require(w > 0 && h > 0 && w <= 65536 && h <= 65536, "window dimensions");
    auto flags = get<uint64_t>(c, at(d, 3));
    require(!(flags &
              ~uint64_t(SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                        SDL_WINDOW_HIDDEN | SDL_WINDOW_BORDERLESS |
                        SDL_WINDOW_FULLSCREEN | SDL_WINDOW_ALWAYS_ON_TOP)),
            "unsupported window flags");
    SDL_Window* x = nullptr;
#ifdef __APPLE__
    bool metal = false;
    SDL_MetalView view = nullptr;
    void* layer = nullptr;
#if !TARGET_OS_IPHONE
    MacProMotionLink pm_link{};
#endif
#elif defined(__linux__)
    nogfx_linux_window* lw = nullptr;
#endif
    run_on_os_main([&] {
#ifdef __APPLE__
      const char* drv = SDL_GetCurrentVideoDriver();
      metal = drv && strcmp(drv, "dummy") != 0;
      if (metal)
        flags |= SDL_WINDOW_METAL;
#endif
      x = SDL_CreateWindow(title, w, h, flags);
      require(x, SDL_GetError());
#ifdef __APPLE__
      if (metal) {
        view = SDL_Metal_CreateView(x);
        if (!view) {
          const char* err = SDL_GetError();
          SDL_DestroyWindow(x);
          x = nullptr;
          throw Error(err);
        }
        layer = SDL_Metal_GetLayer(view);
        if (!layer) {
          SDL_Metal_DestroyView(view);
          SDL_DestroyWindow(x);
          view = nullptr;
          x = nullptr;
          throw Error("SDL_Metal_GetLayer returned null");
        }
#if !TARGET_OS_IPHONE
        pm_link = mac_attach_promotion_link(x, layer);
#endif
      }
#elif defined(__linux__)
      const char* drv = SDL_GetCurrentVideoDriver();
      if (drv && strcmp(drv, "dummy") != 0) {
        SDL_PropertiesID props = SDL_GetWindowProperties(x);
        void* wl_disp = SDL_GetPointerProperty(
            props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
        void* wl_surf = SDL_GetPointerProperty(
            props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
        void* x11_disp = SDL_GetPointerProperty(
            props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
        Sint64 x11_win =
            SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
        if ((wl_disp && wl_surf) || (x11_disp && x11_win != 0)) {
          int pw = 0, ph = 0;
          SDL_GetWindowSizeInPixels(x, &pw, &ph);
          lw = new nogfx_linux_window{};
          if (wl_disp && wl_surf) {
            lw->display = wl_disp;
            lw->wayland_surface = wl_surf;
          } else {
            lw->display = x11_disp;
            lw->x11_window = (unsigned long)x11_win;
          }
          lw->extent.x = pw > 0 ? uint32_t(pw) : 0u;
          lw->extent.y = ph > 0 ? uint32_t(ph) : 0u;
        }
      }
#endif
    });
    auto p = make("Window", x,
                  [x] { run_on_os_main([x] { SDL_DestroyWindow(x); }); });
#ifdef __APPLE__
    if (metal) {
#if !TARGET_OS_IPHONE
      p->destroy = [pm_link, view, x] {
        run_on_os_main([pm_link, view, x] {
          mac_detach_promotion_link(pm_link);
          SDL_Metal_DestroyView(view);
          SDL_DestroyWindow(x);
        });
      };
#else
      p->destroy = [view, x] {
        run_on_os_main([view, x] {
          SDL_Metal_DestroyView(view);
          SDL_DestroyWindow(x);
        });
      };
#endif
      auto q = make("MetalLayer", layer);
      depend(p, q);
    }
#elif defined(__linux__)
    if (lw) {
      auto q = make("LinuxWindow", lw, [lw] { delete lw; });
      depend(p, q);
    }
#endif
    c.output(p);
  } else if (op == "InputSdlCreate") {
    c.args(d, 1, 0);
    sdl_init();
    auto flags = get<uint32_t>(c, at(d, 0));
    require(flags == 0 || flags == SI_SDL_PUMP, "input host flags");
    uint32_t native_flags = flags;
#if defined(__APPLE__) && !TARGET_OS_IPHONE
    bool split_managed = (flags == SI_SDL_PUMP) &&
                         g_os_main_active.load(std::memory_order_acquire);
    if (split_managed)
      native_flags = 0; /* OS main thread feeds events via si_sdl_feed. */
#endif
    si_host* x = nullptr;
    run_on_os_main([&] {
      x = si_sdl_create(native_flags);
      require(x, SDL_GetError());
    });
    auto p = make("InputHost", x,
                  [x] { run_on_os_main([x] { si_sdl_destroy(x); }); });
    p->manual = flags == 0;
    hosts.push_back(p);
#if defined(__APPLE__) && !TARGET_OS_IPHONE
    if (split_managed) {
      std::lock_guard<std::mutex> mg(g_mac_hosts_mu);
      g_mac_hosts.erase(std::remove_if(g_mac_hosts.begin(), g_mac_hosts.end(),
                                       [](const MacHostEntry& e) {
                                         return e.host.expired();
                                       }),
                        g_mac_hosts.end());
      g_mac_hosts.push_back(MacHostEntry{p, {}});
    }
#endif
    c.output(p);
  } else if (op == "InputSdlAttach") {
    c.args(d, 0, 2);
    auto h = c.handle(0, "InputHost"), w = c.handle(1, "Window");
    si_surface s = 0;
    run_on_os_main([&] {
      std::lock_guard<std::mutex> hg(h->op_mu);
      s = si_sdl_attach((si_host*)h->ptr, (SDL_Window*)w->ptr);
    });
    require(s, "surface attachment failed");
    depend(h, w);
#if defined(__APPLE__) && !TARGET_OS_IPHONE
    if (g_os_main_active.load(std::memory_order_acquire) && !h->manual) {
      std::vector<P> keep;
      std::lock_guard<std::mutex> mg(g_mac_hosts_mu);
      for (auto& entry : g_mac_hosts) {
        auto sp = entry.host.lock();
        if (!sp)
          continue;
        bool match = (sp == h);
        keep.push_back(std::move(sp));
        if (match) {
          entry.windows.push_back(w);
          break;
        }
      }
    }
#endif
    c.result = num(s);
    maybe_start_replay_thread(SDL_GetWindowID((SDL_Window*)w->ptr));
  } else if (op == "InputSdlDetach") {
    c.args(d, 1, 1);
    auto h = c.handle(0, "InputHost");
    auto s = uint(at(d, 0));
    surface(h, s);
    SDL_Window* win_ptr = nullptr;
    run_on_os_main([&] {
      std::lock_guard<std::mutex> hg(h->op_mu);
      win_ptr = si_sdl_window((si_host*)h->ptr, s);
      si_sdl_detach((si_host*)h->ptr, s);
    });
    if (win_ptr) {
      P detached_win;
      for (auto& dep : h->deps)
        if (dep->kind == "Window" && dep->ptr == win_ptr) {
          detached_win = dep;
          break;
        }
      if (detached_win) {
        h->deps.erase(std::remove(h->deps.begin(), h->deps.end(), detached_win),
                      h->deps.end());
#if defined(__APPLE__) && !TARGET_OS_IPHONE
        {
          std::vector<P> keep;
          std::lock_guard<std::mutex> mg(g_mac_hosts_mu);
          for (auto& entry : g_mac_hosts) {
            auto hsp = entry.host.lock();
            if (!hsp)
              continue;
            bool match = (hsp == h);
            keep.push_back(std::move(hsp));
            if (match) {
              entry.windows.erase(
                  std::remove_if(entry.windows.begin(), entry.windows.end(),
                                 [&](const std::weak_ptr<N>& ww) {
                                   auto wsp = ww.lock();
                                   if (!wsp)
                                     return true;
                                   bool wmatch = (wsp == detached_win);
                                   keep.push_back(std::move(wsp));
                                   return wmatch;
                                 }),
                  entry.windows.end());
              break;
            }
          }
        }
#endif
      }
    }
  } else if (op == "InputSdlWindow") {
    c.args(d, 1, 1);
    auto h = c.handle(0, "InputHost");
    SDL_Window* x = nullptr;
    {
      std::lock_guard<std::mutex> hg(h->op_mu);
      x = si_sdl_window((si_host*)h->ptr, uint(at(d, 0)));
    }
    c.result = absent();
    if (x) {
      for (auto& w : h->deps)
        if (w->kind == "Window" && w->ptr == x && !w->closed) {
          c.output(w);
          c.result = some(num(0));
          break;
        }
    }
  } else if (op == "InputSdlSurface") {
    c.args(d, 0, 2);
    auto h = c.handle(0, "InputHost"), w = c.handle(1, "Window");
    si_surface s = 0;
    {
      std::lock_guard<std::mutex> hg(h->op_mu);
      s = si_sdl_surface((si_host*)h->ptr, (SDL_Window*)w->ptr);
    }
    c.result = num(s);
    maybe_start_replay_thread(SDL_GetWindowID((SDL_Window*)w->ptr));
  } else if (op == "InputSdlFeed") {
    c.args(d, 0, 2);
    auto h = c.handle(0, "InputHost"), e = c.handle(1, "SdlEvent");
    require(h->manual, "manual feed requires manual host");
    require(!e->deps.empty() && e->deps[0] == h,
            "event belongs to another input host");
    require(e->state == 0, "event already fed");
    int fed = 0;
    run_on_os_main([&] {
      std::lock_guard<std::mutex> hg(h->op_mu);
      fed = si_sdl_feed((si_host*)h->ptr, &((OwnedEvent*)e->ptr)->e);
    });
    c.result = num(fed != 0);
    e->state = 1;
  } else if (op == "InputSdlFailed") {
    c.args(d, 0, 1);
    auto h = c.handle(0, "InputHost");
    std::lock_guard<std::mutex> hg(h->op_mu);
    c.result = num(si_sdl_failed((si_host*)h->ptr) != 0);
  } else if (op == "InputNextSdlEvent") {
    c.args(d, 0, 1);
    auto h = c.handle(0, "InputHost");
    require(h->manual, "manual event mode required");
    SDL_Event event;
    bool got = false;
    run_on_os_main([&] { got = SDL_PollEvent(&event); });
    c.result = absent();
    if (got) {
      auto owned = copy_event(event);
      auto p = make("SdlEvent", owned.get(), [owned] {});
      depend(p, h);
      c.output(p);
      c.result = some(num(0));
    }
  } else if (op == "InputSdlEventInfo") {
    c.args(d, 0, 1);
    auto p = c.handle(0, "SdlEvent");
    auto& e = ((OwnedEvent*)p->ptr)->e;
    auto w = SDL_GetWindowFromEvent(&e);
    c.result = row({num(e.type), num(e.common.timestamp),
                    num(w ? SDL_GetWindowID(w) : 0)});
  } else if (op == "InputPoll") {
    c.args(d, 0, 1);
    auto h = c.handle(0, "InputHost");
    std::vector<V> events;
    size_t bcount = 0;
    uint64_t newest_seq = 0, newest_ts = 0;
    {
      std::lock_guard<std::mutex> hg(h->op_mu);
      auto b = si_poll((si_host*)h->ptr);
      require(b.count <= 1000000, "input batch limit");
      bcount = b.count;
      events.reserve(b.count);
      for (size_t i = 0; i < b.count; i++) {
        newest_seq = b.events[i].seq;
        newest_ts = b.events[i].time_ns;
        events.push_back(input_event(b.events[i]));
      }
    }
    h->size = bcount;
    ++h->serial;
    h->ready = true;
    if (ax_diag_enabled() && bcount > 0) {
      ax_diag_emit(AX_DCAT_INPUT, AX_DK_INPUT_POLL, AX_DPH_INSTANT, h->serial,
                   (uint64_t)bcount, newest_seq, newest_ts);
    }
    c.result = row({num(h->serial), rows(std::move(events))});
  } else if (op == "InputConsume") {
    c.args(d, 2, 1);
    auto h = c.handle(0, "InputHost");
    auto id = uint(at(d, 0));
    auto n = get<size_t>(c, at(d, 1));
    require(h->ready && id == h->serial && n <= h->size,
            "stale batch or consume bounds");
    {
      std::lock_guard<std::mutex> hg(h->op_mu);
      si_consume((si_host*)h->ptr, n);
    }
    h->ready = false;
  } else if (op == "InputCapture" || op == "InputRawPointer" ||
             op == "InputCursor" || op == "InputTextOpen" ||
             op == "InputTextClose" || op == "InputTextAck" ||
             op == "InputTextLayout" || op == "InputTextKeyboard" ||
             op == "InputClipboardRead" || op == "InputClipboardWrite") {
    require(c.h.size() == 1, "handle count");
    auto h = c.handle(0, "InputHost");
    auto s = get<uint64_t>(c, at(d, 0));
    surface(h, s);
    auto host = (si_host*)h->ptr;
    if (op == "InputCapture") {
      record(d, 3, 0);
      auto pid = uint(at(d, 1));
      bool active = get<bool>(c, at(d, 2));
      run_on_os_main([&] {
        std::lock_guard<std::mutex> hg(h->op_mu);
        si_capture(host, s, pid, active);
      });
    } else if (op == "InputRawPointer") {
      record(d, 2, 0);
      bool enabled = get<bool>(c, at(d, 1));
      run_on_os_main([&] {
        std::lock_guard<std::mutex> hg(h->op_mu);
        si_raw_pointer(host, s, enabled);
      });
    } else if (op == "InputCursor") {
      record(d, 2, 0);
      auto cursor = get<uint32_t>(c, at(d, 1));
      require(cursor >= SI_CURSOR_DEFAULT && cursor <= SI_CURSOR_RESIZE_NE_SW,
              "cursor enum");
      run_on_os_main([&] {
        std::lock_guard<std::mutex> hg(h->op_mu);
        si_cursor(host, s, cursor);
      });
    } else if (op == "InputTextOpen") {
      record(d, 2, 0);
      auto state = get<si_text_state>(c, at(d, 1));
      run_on_os_main([&] {
        std::lock_guard<std::mutex> hg(h->op_mu);
        sicheck(si_text_open(host, s, &state));
      });
    } else if (op == "InputTextClose") {
      record(d, 2, 0);
      auto sess = uint(at(d, 1));
      run_on_os_main([&] {
        std::lock_guard<std::mutex> hg(h->op_mu);
        si_text_close(host, s, sess);
      });
    } else if (op == "InputTextAck") {
      record(d, 4, 0);
      auto sess = uint(at(d, 1));
      auto ep = uint(at(d, 2));
      auto rev = uint(at(d, 3));
      run_on_os_main([&] {
        std::lock_guard<std::mutex> hg(h->op_mu);
        sicheck(si_text_ack(host, s, sess, ep, rev));
      });
    } else if (op == "InputTextLayout") {
      record(d, 2, 0);
      auto geometry = get<si_text_geometry>(c, at(d, 1));
      run_on_os_main([&] {
        std::lock_guard<std::mutex> hg(h->op_mu);
        sicheck(si_text_layout(host, s, &geometry));
      });
    } else if (op == "InputTextKeyboard") {
      record(d, 2, 0);
      bool show = get<bool>(c, at(d, 1));
      run_on_os_main([&] {
        std::lock_guard<std::mutex> hg(h->op_mu);
        si_text_keyboard(host, s, show);
      });
    } else if (op == "InputClipboardRead") {
      record(d, 3, 0);
      auto req = uint(at(d, 1));
      auto mime = get<si_text>(c, at(d, 2));
      run_on_os_main([&] {
        std::lock_guard<std::mutex> hg(h->op_mu);
        sicheck(si_clipboard_read(host, s, req, mime));
      });
    } else {
      record(d, 4, 0);
      auto req = uint(at(d, 1));
      auto mime = get<si_text>(c, at(d, 2));
      auto text_v = get<si_text>(c, at(d, 3));
      run_on_os_main([&] {
        std::lock_guard<std::mutex> hg(h->op_mu);
        sicheck(si_clipboard_write(host, s, req, mime, text_v));
      });
    }
  } else
    throw Error("unknown graphics/input/font operation");
  return c.result;
}
} // namespace
static bool is_stateless_local_op(const char* name) {
  return !strcmp(name, "TextAnalyze") || !strcmp(name, "InputNow") ||
         !strcmp(name, "FontStrokePath") || !strcmp(name, "InputNoRange") ||
         !strcmp(name, "GfxGetBackend") ||
         !strcmp(name, "GfxGetTextureFormatInfo") ||
         !strcmp(name, "DiagMark") || !strcmp(name, "DiagConfig") ||
         !strncmp(name, "GfxDefault", 10);
}
static bool is_unlocked_font_op(const char* name) {
  return !strcmp(name, "FontBuildId") || !strcmp(name, "FontOpenFace") ||
         !strcmp(name, "FontOpenFont") || !strcmp(name, "FontShape") ||
         !strcmp(name, "FontEncodeGlyphs") ||
         !strcmp(name, "FontGetGlyphMetrics") ||
         !strcmp(name, "FontGlyphCarets") || !strcmp(name, "FontMapGlyphs") ||
         !strcmp(name, "FontOutline") || !strcmp(name, "FontEncodePath") ||
         !strcmp(name, "FontShaderSource") ||
         !strcmp(name, "FontGetFaceInfo") ||
         !strcmp(name, "FontFaceCoverage") || !strcmp(name, "FontFaceTable") ||
         !strcmp(name, "FontFontMetrics") ||
         !strcmp(name, "FontResultExport") || !strcmp(name, "FontResultSlice");
}
static void encode_error_reply(ng_reply* reply, const char* domain,
                               unsigned code, const char* msg) noexcept {
  try {
    reply->status = 1;
    reply->bytes.clear();
    std::string safe = msg ? msg : "native error";
    if (safe.size() > 4096)
      safe.resize(4096);
    encode(
        row({cord(domain ? domain : "bridge"), num(code), text(safe.c_str())}),
        reply->bytes);
  } catch (...) {
    reply->status = 1;
    reply->bytes.clear();
  }
}
static ng_reply* call_impl(const char* name, ng_handle* const* handles,
                           size_t count, const uint8_t* data, size_t size,
                           uintptr_t session, bool buffer_upload,
                           const uint8_t* buffer_bytes, size_t buffer_size) {
  ng_reply* reply = new (std::nothrow) ng_reply;
  if (!reply)
    return nullptr;
  calling_session = session;
  last_error.clear();

  /* Fast Path 1: Pure stateless local ops (TextAnalyze, InputNow,
   * FontStrokePath, GfxDefault*, etc.) acquire ZERO mutexes! */
  if (!buffer_upload && count == 0 && is_stateless_local_op(name)) {
    try {
      require(size <= limit, "request limit");
      Ctx c;
      c.session = session;
      const uint8_t* p = data;
      size_t items = 0;
      V d = parse(p, data + size, 0, items);
      require(p == data + size, "trailing input");
      V result = dispatch(c, name, d);
      reply->pending = c.pending;
      if (!c.pending)
        encode(result, reply->bytes);
    } catch (const Error& e) {
      encode_error_reply(reply, e.domain.c_str(), e.code, e.what());
    } catch (const std::exception& e) {
      encode_error_reply(reply, "bridge", 2, e.what());
    } catch (...) {
      encode_error_reply(reply, "bridge", 2, "unknown exception");
    }
    return reply;
  }

  /* Fast Path 2: Font ops (FontOpen*, FontBuildId, FontShape, FontEncodeGlyphs,
   * etc.) briefly lock global mutex to resolve handles and find their owning
   * FontContext, then drop global mutex and serialize under font_ctx->op_mu.
   * Never holds global mutex and font_ctx->op_mu simultaneously (lock order is
   * strictly mutex -> op_mu only during retire/garbage cleanup). If no valid
   * FontContext handle is present (e.g. invalid handle type), fall through to
   * the slow path so validation runs under global mutex. */
  if (!buffer_upload && count > 0 && count <= 256 &&
      is_unlocked_font_op(name)) {
    P font_ctx;
    std::vector<P> resolved_h;
    bool handles_ok = true;
    {
      std::lock_guard<std::recursive_mutex> g(mutex);
      resolved_h.reserve(count);
      for (size_t i = 0; i < count; i++) {
        if (!handles[i] || !handles[i]->h || !handles[i]->h->p) {
          handles_ok = false;
          break;
        }
        resolved_h.push_back(handles[i]->h->p);
      }
      if (handles_ok)
        font_ctx = find_font_context(resolved_h);
    }
    if (handles_ok && font_ctx) {
      std::vector<P> local_made;
      try {
        require(size <= limit, "request limit");
        Ctx c;
        c.session = session;
        c.h = std::move(resolved_h);
        const uint8_t* p = data;
        size_t items = 0;
        V d = parse(p, data + size, 0, items);
        require(p == data + size, "trailing input");
        V result;
        {
          std::unique_lock<std::mutex> flock(font_ctx->op_mu);
          deferred_resources = &local_made;
          struct ResetDeferred {
            ~ResetDeferred() {
              deferred_resources = nullptr;
            }
          } reset_deferred;
          result = dispatch(c, name, d);
        }
        reply->pending = c.pending;
        if (!c.pending) {
          encode(result, reply->bytes);
          if (!local_made.empty() || !c.out.empty()) {
            std::lock_guard<std::recursive_mutex> g(mutex);
            for (auto& made : local_made)
              register_resource(made);
            for (auto& out : c.out) {
              auto h = std::make_shared<H>(H{out, false});
              out->my_wrappers.push_back(h);
              reply->handles.push_back(new ng_handle{h});
            }
          }
        }
      } catch (const Error& e) {
        encode_error_reply(reply, e.domain.c_str(), e.code, e.what());
      } catch (const std::exception& e) {
        encode_error_reply(reply, "bridge", 2, e.what());
      } catch (...) {
        encode_error_reply(reply, "bridge", 2, "unknown exception");
      }
      return reply;
    }
  }

  std::unique_lock lock(mutex);
  try {
    require(count <= 256 && size <= limit, "request limit");
    Ctx c;
    c.lock = &lock;
    c.session = session;
    c.buffer_upload = buffer_upload;
    c.buffer_bytes = buffer_bytes;
    c.buffer_size = buffer_size;
    require(!buffer_upload || !strcmp(name, "GfxUploadBuffer") ||
                !strcmp(name, "GfxUploadBufferRelocated") ||
                !strcmp(name, "GfxUploadBufferBatch"),
            "invalid buffer operation");
    c.releasing = strstr(name, "Destroy") || strstr(name, "Close") ||
                  strstr(name, "Release");
    // Share affinity metadata with the PLAN dispatcher. CPU text analysis
    // must remain callable from a foot/worker as well as the root actor.
    bool local = false;
#define NG_OP(op, ui)                                                          \
  if (strcmp(name, op) == 0)                                                   \
    local = !(ui);
#include "../include/ops.def"
#include "../include/buffer_ops.def"
#undef NG_OP
    if (!local) {
      require(render_thread(), "graphics/input must run on the UI owner");
      retire();
    }
    for (size_t i = 0; i < count; i++) {
      if (buffer_upload && i == 1) {
        c.h.push_back({});
        continue;
      }
      require(handles[i] && handles[i]->h, "closed resource");
      if (!handles[i]->h->p)
        throw Error(handles[i]->h->stale ? "stale resource generation"
                                         : "closed resource");
      c.h.push_back(handles[i]->h->p);
    }
    const uint8_t* p = data;
    size_t items = 0;
    V d = parse(p, data + size, 0, items);
    require(p == data + size, "trailing input");
    nogfx_set_error_callback(error_callback);
    V result = dispatch(c, name, d);
    nogfx_set_error_callback(nullptr);
    for (size_t i = 0; i < count; i++)
      if (handles[i] && handles[i]->h->p && handles[i]->h->p->closed) {
        garbage.push_back(handles[i]->h->p);
        handles[i]->h->p.reset();
      }
    reply->pending = c.pending;
    if (!c.pending) {
      encode(result, reply->bytes);
      for (auto& out : c.out) {
        auto h = std::make_shared<H>(H{out, false});
        out->my_wrappers.push_back(h);
        reply->handles.push_back(new ng_handle{h});
      }
    }
  } catch (const Error& e) {
    encode_error_reply(reply, e.domain.c_str(), e.code, e.what());
  } catch (const std::exception& e) {
    encode_error_reply(reply, "bridge", 2, e.what());
  } catch (...) {
    encode_error_reply(reply, "bridge", 2, "unknown exception");
  }
  nogfx_set_error_callback(nullptr);
  return reply;
}
extern "C" ng_reply* ng_call(const char* name, ng_handle* const* handles,
                             size_t count, const uint8_t* data, size_t size,
                             uintptr_t session) {
  return call_impl(name, handles, count, data, size, session, false, nullptr,
                   0);
}
extern "C" ng_reply* ng_call_buffer(const char* name, ng_handle* const* handles,
                                    size_t count, const uint8_t* data,
                                    size_t size, uintptr_t session,
                                    const uint8_t* bytes, size_t byte_count) {
  return call_impl(name, handles, count, data, size, session, true, bytes,
                   byte_count);
}
extern "C" void ng_reply_free(ng_reply* r) {
  delete r;
}
extern "C" bool ng_reply_pending(const ng_reply* r) {
  return r->pending;
}
extern "C" unsigned ng_reply_status(const ng_reply* r) {
  return r->status;
}
extern "C" const uint8_t* ng_reply_bytes(const ng_reply* r, size_t* n) {
  *n = r->bytes.size();
  return r->bytes.data();
}
extern "C" size_t ng_reply_count(const ng_reply* r) {
  return r->handles.size();
}
extern "C" ng_handle* ng_reply_take(ng_reply* r, size_t i) {
  auto h = r->handles.at(i);
  r->handles[i] = nullptr;
  return h;
}
extern "C" void ng_handle_free(void* value) {
  auto h = (ng_handle*)value;
  std::lock_guard lock(mutex);
  if (h && h->h && h->h->p)
    garbage.push_back(h->h->p);
  weak_dirty = true;
  delete h;
}
extern "C" size_t ng_handle_charge(const ng_handle* h) {
  std::lock_guard lock(mutex);
  return h && h->h && h->h->p
             ? sizeof(N) + size_t(std::min<uint64_t>(h->h->p->size,
                                                     SIZE_MAX - sizeof(N)))
             : 0;
}
extern "C" void ng_poll(void) {
  std::unique_lock<std::recursive_mutex> lock(mutex);
  if (!render_thread())
    return;
  retire();
  if (!closing_sessions.empty()) {
    for (auto session : closing_sessions) {
      for (auto& f : flights)
        if (f.device->session == session)
          nogfx_wait_idle((nogfx_device*)f.device->ptr);
      /* Wait for any armed GPU timeline wake threads on this session's
       * timelines to unwind now that all submitted GPU work has completed. */
      std::vector<std::shared_ptr<TimelineWaiter>> session_waiters;
      for (auto& [raw, weak] : resources)
        if (auto p = weak.lock())
          if (p->session == session && p->tl_waiter)
            session_waiters.push_back(p->tl_waiter);
      if (!session_waiters.empty()) {
        lock.unlock();
        for (auto& w : session_waiters) {
          std::unique_lock<std::mutex> lk(w->mu);
          w->cv.wait(lk, [&] { return !w->in_wait && w->wait_val == 0; });
        }
        lock.lock();
      }
      retire();
      std::vector<P> to_close;
      for (auto& [raw, weak] : resources)
        if (auto p = weak.lock())
          if (p->session == session && !p->closed)
            to_close.push_back(std::move(p));
      for (auto& p : to_close)
        close_resource(p);
      for (auto& weak : hosts)
        if (auto h = weak.lock())
          h->wait_deadlines.erase(session);
      muted.erase(std::remove(muted.begin(), muted.end(), session),
                  muted.end());
      diagnostics.erase(
          std::remove_if(diagnostics.begin(), diagnostics.end(),
                         [&](auto& x) { return x.first == session; }),
          diagnostics.end());
    }
    closing_sessions.clear();
    weak_dirty = true;
    retire();
  }
  if (weak_dirty || ++poll_compact_ticks >= 256) {
    weak_dirty = false;
    poll_compact_ticks = 0;
    hosts.erase(std::remove_if(hosts.begin(), hosts.end(),
                               [](auto& w) { return w.expired(); }),
                hosts.end());
  }
  input_pump();
}
extern "C" void ng_shutdown(uintptr_t session) {
  bool run_poll = false;
  {
    std::lock_guard lock(mutex);
    closing_sessions.push_back(session);
    run_poll = render_thread();
  }
  if (run_poll)
    ng_poll();
}
extern "C" void ng_set_render_thread(void) {
  std::lock_guard<std::mutex> g(g_render_thread_mu);
  g_render_thread_id = std::this_thread::get_id();
  g_render_thread_set = true;
}
extern "C" void ng_clear_render_thread(void) {
  std::lock_guard<std::mutex> g(g_render_thread_mu);
  g_render_thread_set = false;
  g_render_thread_id = {};
}
extern "C" bool ng_is_render_thread(void) {
  return render_thread();
}
extern "C" bool ng_in_frame(void) {
  return g_in_frame_count.load(std::memory_order_acquire) > 0;
}
extern "C" void ng_set_wake_callback(void (*fn)(void)) {
  g_wake_cb.store(fn, std::memory_order_release);
}
#if defined(__APPLE__) && !TARGET_OS_IPHONE
static bool SDLCALL os_main_event_filter(void*, SDL_Event* ev) {
  if (!ev || !g_os_main_active.load(std::memory_order_acquire) ||
      !os_main_thread())
    return true;
  uint32_t wake_ev = g_os_main_wake_event.load(std::memory_order_acquire);
  /* shrine_input_cocoa.m intercepts NSEventMaskScrollWheel via a local monitor
   * and returns nil after calling SDL_PushEvent(&user_ev), so Cocoa's
   * nextEventMatchingMask: does not wake until the timeout expires. Deliver
   * native scroll user events synchronously on the OS main thread at 0ms
   * latency and wake the render thread immediately. */
  if (ev->type >= SDL_EVENT_USER && ev->type != wake_ev) {
    std::vector<P> live_hosts;
    {
      std::lock_guard<std::mutex> g(g_mac_hosts_mu);
      live_hosts.reserve(g_mac_hosts.size());
      for (auto& entry : g_mac_hosts) {
        auto h = entry.host.lock();
        if (h && !h->closed.load(std::memory_order_acquire))
          live_hosts.push_back(std::move(h));
      }
    }
    bool woke = false;
    for (auto& h : live_hosts) {
      if (h->closed.load(std::memory_order_acquire))
        continue;
      std::lock_guard<std::mutex> hg(h->op_mu);
      if (si_sdl_feed((si_host*)h->ptr, ev))
        woke = true;
    }
    live_hosts.clear();
    if (woke) {
      auto cb = g_wake_cb.load(std::memory_order_acquire);
      if (cb)
        cb();
    }
    return false;
  }
  return true;
}
#endif
extern "C" void ng_os_main_prepare(void) {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
  SDL_SetHint(SDL_HINT_MAC_SCROLL_MOMENTUM, "1");
  if (!(SDL_WasInit(SDL_INIT_VIDEO) & SDL_INIT_VIDEO))
    SDL_InitSubSystem(SDL_INIT_VIDEO);
  uint32_t ev_type = g_os_main_wake_event.load(std::memory_order_acquire);
  if (ev_type == 0) {
    ev_type = SDL_RegisterEvents(1);
    g_os_main_wake_event.store(ev_type, std::memory_order_release);
  }
  g_os_main_stop.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> g(g_os_main_mu);
    g_os_main_active.store(true, std::memory_order_release);
  }
  SDL_SetEventFilter(os_main_event_filter, nullptr);
  if (ax_diag_enabled())
    ax_diag_emit(AX_DCAT_META, AX_DK_CLOCK_SYNC, AX_DPH_INSTANT,
                 ax_diag_now_ns(), SDL_GetTicksNS(), 0, 0);
#endif
}
extern "C" void ng_os_main_run(void) {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
  if (!g_os_main_active.load(std::memory_order_acquire))
    ng_os_main_prepare();
  uint32_t wake_ev = g_os_main_wake_event.load(std::memory_order_acquire);
  SDL_Event ev;
  while (!g_os_main_stop.load(std::memory_order_acquire)) {
    if (!SDL_WaitEventTimeout(&ev, 16))
      continue;
    bool woke = false;
    do {
      if (wake_ev != 0 && ev.type == wake_ev)
        continue;
      if (ax_diag_enabled() &&
          (ev.type == SDL_EVENT_MOUSE_MOTION ||
           ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
           ev.type == SDL_EVENT_MOUSE_BUTTON_UP ||
           ev.type == SDL_EVENT_KEY_DOWN || ev.type == SDL_EVENT_KEY_UP ||
           ev.type == SDL_EVENT_TEXT_INPUT ||
           ev.type == SDL_EVENT_MOUSE_WHEEL)) {
        uint32_t ex = 0, ey = 0;
        if (ev.type == SDL_EVENT_MOUSE_MOTION) {
          ex = (uint32_t)(int32_t)std::lround(ev.motion.x);
          ey = (uint32_t)(int32_t)std::lround(ev.motion.y);
        } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                   ev.type == SDL_EVENT_MOUSE_BUTTON_UP) {
          ex = (uint32_t)(int32_t)std::lround(ev.button.x);
          ey = (uint32_t)(int32_t)std::lround(ev.button.y);
        }
        ax_diag_emit(AX_DCAT_INPUT, AX_DK_OS_SDL_RX, AX_DPH_INSTANT,
                     (uint64_t)ev.type, ev.common.timestamp,
                     (uint64_t)ev.window.windowID,
                     ((uint64_t)ex << 32) | (uint64_t)ey);
      }
      if (ev.type == SDL_EVENT_QUIT) {
        std::vector<std::pair<P, std::vector<P>>> snap;
        {
          std::lock_guard<std::mutex> g(g_mac_hosts_mu);
          for (auto& entry : g_mac_hosts) {
            auto h = entry.host.lock();
            if (!h || h->closed.load(std::memory_order_acquire))
              continue;
            std::vector<P> wins;
            for (auto& ww : entry.windows) {
              auto w = ww.lock();
              if (w && !w->closed.load(std::memory_order_acquire))
                wins.push_back(std::move(w));
            }
            snap.emplace_back(std::move(h), std::move(wins));
          }
        }
        for (auto& [h, wins] : snap) {
          if (h->closed.load(std::memory_order_acquire))
            continue;
          std::lock_guard<std::mutex> hg(h->op_mu);
          for (auto& w : wins) {
            if (w->closed.load(std::memory_order_acquire))
              continue;
            SDL_Event close_ev{};
            close_ev.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
            close_ev.window.timestamp = SDL_GetTicksNS();
            close_ev.window.windowID = SDL_GetWindowID((SDL_Window*)w->ptr);
            si_sdl_feed((si_host*)h->ptr, &close_ev);
            woke = true;
          }
        }
      } else {
        std::vector<P> live_hosts;
        {
          std::lock_guard<std::mutex> g(g_mac_hosts_mu);
          live_hosts.reserve(g_mac_hosts.size());
          for (auto& entry : g_mac_hosts) {
            auto h = entry.host.lock();
            if (h && !h->closed.load(std::memory_order_acquire))
              live_hosts.push_back(std::move(h));
          }
        }
        for (auto& h : live_hosts) {
          if (h->closed.load(std::memory_order_acquire))
            continue;
          std::lock_guard<std::mutex> hg(h->op_mu);
          if (si_sdl_feed((si_host*)h->ptr, &ev))
            woke = true;
        }
      }
    } while (!g_os_main_stop.load(std::memory_order_acquire) &&
             SDL_PollEvent(&ev));
    if (woke) {
      auto cb = g_wake_cb.load(std::memory_order_acquire);
      if (cb)
        cb();
    }
  }
  SDL_SetEventFilter(nullptr, nullptr);
  {
    std::lock_guard<std::mutex> g(g_os_main_mu);
    g_os_main_active.store(false, std::memory_order_release);
  }
  /* Drain any SDL_RunOnMainThread requests that entered before active cleared.
   */
  for (;;) {
    SDL_PumpEvents();
    std::unique_lock<std::mutex> g(g_os_main_mu);
    if (g_os_main_inflight == 0)
      break;
    g_os_main_cv.wait_for(g, std::chrono::milliseconds(1));
  }
#endif
}
extern "C" void ng_os_main_stop(void) {
#if defined(__APPLE__) && !TARGET_OS_IPHONE
  g_os_main_stop.store(true, std::memory_order_release);
  uint32_t wake_ev = g_os_main_wake_event.load(std::memory_order_acquire);
  if (wake_ev != 0) {
    SDL_Event ev{};
    ev.type = wake_ev;
    SDL_PushEvent(&ev);
  }
#endif
}
