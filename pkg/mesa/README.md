# libmesa native syscalls

This package gives the runtime what Shrine's networking needs of libmesa, as
23 opset-83 syscalls: an engine on the Mesa-v1 wire, one UDP endpoint for all
peers, the authority that holds each peer's accepted key (`mesa-jael`), and
custody of the world's own keys (`mesa-keys`). Native values are
resource-owning wormholes, with Rust type checks at each operation. libmesa is
a Cargo git dependency at one commit,
[gwbtc/libmesa at 8ae492ab](https://github.com/gwbtc/libmesa/tree/8ae492ab504e5aacc92da5e2e352179dbd040b4b),
named in `Cargo.toml` and in `Cargo.lock`. No copy of it is in this repository.

Small records travel as normal PLAN data. Stateful native values travel as
wormholes. The engine is libmesa's `SignedPublic` engine on Mesa-v1; the old
experimental wire is not reachable from here.

[TARGET_SPEC.md](TARGET_SPEC.md) is an earlier proposal for a flow interface.
It is not implemented, and it describes a bridge that had 199 calls.

## Calling convention

Every syscall takes `(handles, data)` and returns `[status, data, handles]`.
Use the ordinary RPLAN opset-83 call mechanism with a `Mesa...` name. The handle
argument is a shallow row of wormholes; the data argument is forced to normal
form. Replies containing wormholes must be consumed through host evaluation,
not forced to normal form or persisted. [API.md](API.md) lists every operation,
field order and ownership transfer.

For example, in language-neutral notation (not a PLAN source program):

```
[0, 0, [config]]   = MesaConfig([], [])
[0, fields, []]    = MesaConfigFields([config], [])
[0, 0, [endpoint]] = MesaEndpoint([], [bar("127.0.0.1:0"), 1472, 16])
[0, 0, []]         = MesaClose([config], [])
```

No host address or numeric object-ID map is exposed. The C host entry is
`pl_mesa_call` in `plan/mesa.h`; embedding callers must retain roots and obey the
store's mutator-scope contract. The PLAN path also enforces RPLAN mode and marks
these calls as host effects, including worker-thread blocking coordination.

## Lifetime and collection

The wormhole and its inline opaque pointer live in nonmoving gc2. Rust owns the
pointed-to object and its internal buffers; these are reclaimed by a native
finalizer attached to the gc2 allocation. This preserves upstream allocator and
Drop contracts. It does not relocate libmesa's allocations into
gc2. Ordinary byte-buffer wormholes still keep their backing bytes inline in
gc2 as before.

Aliases refer to the same handle. `MesaClose` drops the native object immediately;
later uses of any alias return an error. Consuming constructors move native
objects and leave their old handles closed, even if the native constructor then
fails. Wrapper memory is collected later.

Unreachable resources are queued by sweeping or rollback, and destroyed outside
the allocator mutex at a host GC poll, explicit finalizer drain, GC wait, or store
teardown. Finalizers are exactly once and may run on different host threads.
They must never reenter PLAN, publish roots or resurrect objects. Native destructors
close sockets and run the upstream secret-zeroizing Drop implementations. Use
`MesaClose` when timing matters.

Each handle has a mutex; calls acquire multiple handles in address order.
Duplicate occurrences of one handle in a single call are rejected. Foreign
memory estimates contribute to gc2 collection pressure and `external_bytes`.
These estimates include bound pages, reads in progress and pending
checkpoints, but are not a hard quota or exact accounting.

## Boundaries

- Normalization, hashing and persistence reject reachable wormholes.
- Native resources are unavailable during actor record/replay: native state and
  external effects have no replay encoding. Calls return a normal error.
- Existing actor `SendCaps` transfers actor capabilities only. Keep a native Mesa
  owner in one actor and send it normal commands/results.
- Input/reply encoding is limited to 16 MiB, nesting depth 64, one million input
  values and 64 input handles. `Config` adds bounded resource limits on top of
  libmesa validation.
- Native errors are returned as diagnostic bars. Panics are caught at the Rust
  FFI boundary and affected input handles become poisoned; fatal allocation
  failure is not recoverable.
- `Persist`, `Remove` and `KeysImport` use the existing RPLAN file-root policy.
- The bridge gives no key, no shared secret and no signature to the caller.
  A seed goes from its file into the bridge. The engine signs the pages it
  serves and nothing else.
- Identity is what the caller tells the authority. Until a domain has a
  verifier, the caller is the verifier of the domains it registers.

## Build and validation

The default Make build links the bridge. Cargo and a compatible Rust toolchain
are required; Cargo.lock pins dependencies, libmesa among them, and the first
build fetches them.

```
make BUILD_TYPE=debug
make BUILD_TYPE=debug test
make test-mesa
```

`MESA_LIB=/absolute/path/libenki_mesa.a` uses a prebuilt bridge. Nix builds the
locked Rust dependency separately and supplies it to each C configuration.
`make MESA=0 BUILD_DIR=build/debug-no-mesa BUILD_TYPE=debug` builds C-only tooling;
the opcode names remain registered and return an unavailable error. Use separate
build directories when changing this compile-time option. Installation includes
`libenki_mesa.a` alongside the C archives; static embedders must link that archive
and the platform libraries listed in the Makefile.

The C tests exercise ordinary and known-op dispatch, closed aliases, both GCs,
normal-form rejection, every registered opcode, and the file root. The Rust
tests run two and three worlds over loopback UDP: public and private pages, a
poke, a page asked for by the wrong peer, a peer with no prefix, a packet of
the old wire, a change of key, and restored authority and key files.

## Maintenance

`include/ops.def` is append-only because opcode indices appear in compiled
bytecode. A name that no longer runs stays there. `src/operations.rs` has the
names that run; a test checks that each of them is in the registry and in the
reference, and that every other name answers "unknown". Keep the internal FFI representation opaque;
changes to native Rust layouts do not change the PLAN representation.
