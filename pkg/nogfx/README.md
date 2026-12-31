# Graphics, input and fonts from PLAN

The bridge implements the op-set-83 operations in [TARGET_SPEC.md](TARGET_SPEC.md).
`include/ops.def` and `include/buffer_ops.def` preserve registration order. `primops.plan` contains
ordinary PLAN wrappers for every operation; it has no Reaver macro dependency.

```sh
nix develop
make BUILD_TYPE=debug
build/debug/bin/wisp pkg/nogfx primops smoke
```

Calls take a shallow row of native handles and a normal data row, returning
`[status, data, handles]`. Read the catalog for exact field order. Bytes are
sentinel bars; floats are f32 bits; signed fields are zigzag naturals. Never
normalize or persist handles. Both interpreted and compiled calls use the same
codecs. Resources are confined to their creating PLAN thread's session.

Graphics/input requests park the actor and execute on the executor caller
(the process UI thread). Both deterministic and multithreaded executors pump
requests; mailbox delivery cannot accidentally wake a graphics waiter.
Timeline waits are polled without blocking other actors. Font calls run on the
calling worker, serialized with native lifetime work. Host embedders can use
`plan/nogfx.h`; they must hold the store mutator scope, root inputs/replies,
and service graphics on the UI thread. `pl_nogfx_service` returns false for a
pending wait. Poll native retirement on that UI thread with `pl_nogfx_poll`.
Thread teardown closes its native session; shutdown and finalization can queue
releases that the UI owner must drain.

Dependencies retain native parents independently of public handle aliases.
Close invalidates aliases; submissions retain their resources through their
completion timeline. Reset invalidates command buffers. Frame views expire on
presentation and are never passed to the owned-view destructor. CPU writes
reject storage referenced by recorded commands; readback rejects in-flight
access. Reset the command pool before reusing upload storage. Foreign memory
charges are estimates, including heaps, font bytes and retained font results.

Nix enables graphics on aarch64-darwin and x86_64-linux; macOS binaries require
macOS 26. Make detects the six pkg-config modules (`nogfx`, `shrine-input-sdl`,
`shrine-font-hb`, `freetype2`, `icu-uc`, `icu-i18n`). `NOGFX=0` preserves every opcode and returns unavailable
errors. Use a different build directory when changing this option. The C++20
bridge object is included in `libplan.a`; static embedders must also link those
six pkg-config libraries and the C++ runtime. No C++ types cross the PLAN ABI.

## Validation

```sh
python3 pkg/nogfx/tools/check.py "$(pkg-config --variable=includedir nogfx)"
make BUILD_TYPE=debug build/debug/tests/unit/test_plan_nogfx
SDL_VIDEODRIVER=dummy build/debug/tests/unit/test_plan_nogfx
# Hardware test outside the Nix build sandbox:
SDL_VIDEODRIVER=dummy ENKI_TEST_GPU=1 build/debug/tests/unit/test_plan_nogfx
# Stronger collection discipline, in a separate build directory:
make BUILD_TYPE=debug BUILD_DIR=build/nogfx-stress GC_STRESS=1 \
  build/nogfx-stress/tests/unit/test_plan_nogfx
SDL_VIDEODRIVER=dummy ENKI_TEST_GPU=1 \
  build/nogfx-stress/tests/unit/test_plan_nogfx
```

The Nix shell/checks set `ENKI_TEST_FONT` to a pinned DejaVu font. Outside Nix,
set it to a readable font file. Hardware tests explicitly skip without
`ENKI_TEST_GPU`; font integration explicitly skips without a font path. Tests
cover all registrations, malformed calls, defaults, close/alias behavior,
record/replay rejection, GC, both dispatch forms, both executors, input batch
acknowledgement, shaping/result export, GPU copy/readback after closing the
heap, submission/timeline completion and pool invalidation. These are not
claims that every shader or backend feature has a hardware integration test.

## Current boundaries

- Linux headless, Wayland, and X11 Vulkan presentation are wired via SDL3
  `nogfx_linux_window`. macOS windows use SDL Metal views. Mobile hosts are not packaged.
- The bridge accepts compiled SPIR-V/metallib. Font shader source still needs a
  matching shader compiler and integration shader; it is not directly a PSO.
- Native fatal diagnostics may abort, as documented by no-gfx. The bridge is not
  a GPU shader sandbox and does not implement crash isolation.
- Relocations within a heap are supported. Cyclic references between distinct
  heaps are rejected; acyclic references are retained conservatively until the
  containing heap is released. This can retain more memory than the live byte
  ranges alone require.
- A font result in native mode retains its owner and a decoded immutable copy.
  Export is bounded to 16 MiB; slice permits bounded access to larger results.
- The service owns the per-thread native error callback while executing a call.
  It restores the default callback afterward; upstream provides no callback getter.
- SDL manual event handles must be fed exactly once to their originating host;
  platform-private payloads are opaque. Application-owned SDL event loops should
  use the manual mode consistently instead of mixing two consumers.

`tools/generate.py INCLUDE_DIR` regenerates record codecs, the opcode inventory
and PLAN wrappers from the pinned headers and catalog. It rejects reordering
existing opcodes. Run the formatter afterward. Update the manifest and native
handlers explicitly when bumping the dependency.

CPU byte buffers are available independently of graphics, with Reaver wrappers
in `reaver/bytebuffer.rvr`. `GfxUploadBuffer`, `GfxUploadBufferRelocated`, and
`GfxUploadBufferBatch` accept these opaque resources directly and avoid
frame-sized bar serialization. See [the buffer API](../plan/BYTEBUFFER_SPEC.md)
for bounds, lifetime, typed packing and ownership rules.
