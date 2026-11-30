# Mesa syscall reference

All operations belong to opset 83 and take exactly two arguments: a row of
wormholes and a normal data row. Prefix every operation below with `Mesa`.
The reply is `[status, data, new_handles]`; status 0 is success, status 1 carries
error text in `data` and an empty handle row. `→` lists the new handles in order;
where no data is specified it is 0. `—` means an empty input handle row.
`!` consumes the native object, invalidating every alias of that wormhole.
Consumption can happen before a native constructor returns an error; do not
retry using consumed inputs. Other input handles are borrowed for the call.

Rows are PLAN applications headed by 0; the empty row is nat 0. Bytes and text
are **bars**: bytes followed by a terminal byte 1, interpreted as a little-endian
nat. This preserves trailing zeroes. Operation names themselves are ordinary
cord nats, without this sentinel. Booleans are 0/1. An optional value is 0 or a
one-element row. All indices are zero-based. Scalar overflow is an error.

## Operations

These operations drive libmesa as it means to be driven: an engine on the
Mesa-v1 wire that holds no seed of the caller, one UDP endpoint for all peers,
the authority (`mesa-jael` over `mesa-pki`: the accepted identity of each peer,
the domains and each change of key) and key custody (`mesa-keys`). One actor is
the caller of an engine, its endpoint, its authority and its keys. `?` marks an
optional input handle.

| Operation (Mesa prefix) | Input handles, in order | Data argument | Successful output |
| --- | --- | --- | --- |
| `Close` | Any! | [] | 0 |
| `Config` | — | core_config or [] | → Config |
| `ConfigFields` | Config | [] | core_config |
| `EngineConfigured` | Config | [local_id, domain, prefix] | → Engine, closed until `KeysSync` |
| `EngineStep` | Engine, Endpoint? | \[[event...]\] | \[[result...], optional_tick\] |
| `EngineSpace` | Engine | [command, peer_id, fields...] | by command, below |
| `PacketNames` | — | [bytes, wire_limits, domain] | 0, or [kind, name...] |
| `NamePass` | — | [first_public_key, live_public_key, domain] | [pass, name] |
| `Prefix` | — | [id] | prefix bytes |
| `Endpoint` | — | [bind_address, max_packet, max_routes] | → Endpoint |
| `EndpointContact` | Endpoint | [local_id, life, domain, incarnation, timeout] | 0 |
| `ProofPath` | — | [receiver_id, receiver_life] | path bytes |
| `ProofPage` | — | [pass, sender_id, sender_life, receiver_id, receiver_life] | page bytes |
| `EndpointSocket` | Endpoint | [] | [address text, wait number] |
| `EndpointStep` | Endpoint | \[[command...]\] | [result...], one for each command |
| `WaitReadable` | — | [wait number, milliseconds] | 0 time passed, 1 readable, 2 endpoint closed |
| `Resolve` | — | [host, port] | [address text...] |
| `Authority` | — | [incarnation, checkpoint or 0, pki_limits or 0] | → Authority |
| `AuthorityStep` | Authority | \[[command...]\] | \[[result...], pending proposal or 0\] |
| `AuthorityPeer` | Authority | [peer_id] | [revision, point or 0, policy or 0] |
| `AuthoritySync` | Authority, Engine, Endpoint? | \[[peer_id...]\] | \[[result...], optional_tick\] |
| `Keys` | — | \[peer_id, domain, incarnation, host_epoch, timeout, 0 or [manifest, floor]\] | → Keys |
| `KeysImport` | Keys | \[path, [version, life, rift, create]\] | [public_key, created] |
| `KeysStep` | Keys, Authority | [command, fields...] | by command, below |
| `KeysSync` | Keys, Authority, Engine, Endpoint? | [] | [result, optional_tick] |
| `Persist` | — | [path, bytes] | 0, when the bytes and the name are on the disk |
| `Remove` | — | [path, 0] | 0, when the file is gone (also when it was not there) |

**`EngineConfigured`.** The engine speaks Mesa-v1. `prefix` is what Mesa binds
each signature of this world to, and each check of a page for one peer. A
signature covers the prefix of its publisher, the path and the hash of the
content. A page's path must therefore say its version: nothing else in a
signature does.

**Results.** A result is `[0, [record...]]` or `[1, error text]`. A record is an
action of the engine (see Records and enums), with one difference: when an Endpoint is
given, a send goes to the socket in the same call, under the send gate of the
engine, and its record is `[Sent, peer_id, attachment, pressure]` (pressure 1:
the socket did not take it) or `[Unsent, peer_id, attachment, error text]`.
Thus a packet that an old credential made is not sent after a change of
credential. `optional_tick` is the next time the engine must be told.

**`EngineStep`.** An event is a tag bar and its data:

- `[Bind, path, bytes, optional_peer]`: with a peer, the page is served to
  that peer only, and Mesa checks it with what the two worlds share
- `[Unbind, path]`, `[RetireBefore, prefix, suffix]`
- `[Read, request_id, peer_id, path]` for a signed page, and
  `[ReadPrivate, request_id, peer_id, path]` for a page bound for this world
- `[Poke, peer_id, path, ack]`: sends the page at `path`, which is bound for
  that peer, in one packet that also carries the name `ack`
- `[Cancel, request_id]`, `[AdvanceTo, tick]`,
  `[Receive, claimed_peer, attachment, packet_bytes]`,
  `[SetService, peer_id, allowed]`,
  `[ReplaceAttachment, peer_id, expected_generation, generation, attached]`
- `[Namespace, peer_id, prefix]`: the prefix of a peer's names. An engine
  holds no page of a peer it has no prefix for, and a prefix never changes.

All events are read before the first one runs. The
batch has at most 256 events. It stops after an event that the engine refuses,
or when its output passes 8 MiB; there are then fewer results than events, and
the caller sends the rest again. Peers and their keys come only through
`AuthoritySync`; the local key comes only through `KeysSync`.

**`EndpointStep`.** `[SetRoute, peer_id, expected_generation, generation, address or 0]` gives `[0]`. `[Send, peer_id, attachment, bytes]` gives
`[0, pressure]`. `[Receive, attempts]` (at most 64) gives `[0, [[peer_id, attachment, bytes]...], discarded, error text or 0, [knock...]]`. `[Advance, tick]` gives `[0]`: it tells the time to first contact (see below). A refused command gives
`[1, error text]` and the next command still runs. A datagram from an address
that is not a route is discarded, unless the endpoint hears strangers (see First contact). The generation of a route is the attachment
of its peer in the engine.

**`AuthorityStep`.** Commands: `[Advance, tick]`, `[Register, domain, expected, generation]`, `[Ready, domain, available, ready]`, `[Accept, expected_revision, point]`, `[Block, peer_id, blocked]`, `[Commit, incarnation, revision]`. A point is `[peer_id, domain, life, rift, public_key, evidence]`. Each result is `[0]` or `[1, error text]`; a refused
command ends the batch. A proposal is `[[incarnation, revision], base_revision, checkpoint]`. Each proposal replaces the one before it and
holds all of its changes. Write the checkpoint with `Persist`, then `Commit`
its token: a peer is not served before that. After `Authority` restores a
checkpoint, give a new incarnation; every peer is closed until it is
accepted again.

`Accept` is `mesa-jael`'s `resolve`: it makes a verification request for the
point. Until a verifier for a domain exists, the caller is the verifier of
each domain that it registered, and the bridge completes the request in the
same call. `mesa-jael` refuses a lower life or rift (`Rollback`), a different
key at the same life (`Conflict`), and a peer that the operator blocked
(`Unavailable`). It takes 256 requests in each second of its clock; give it
the time with `Advance`. A time that is earlier than the last one is ignored.

**`AuthorityPeer`.** The point is `[domain, life, rift, public_key, provider_generation]`. The policy is `[ordinary, operator_blocked, withdrawn, domain_active, ready, committed, revalidated]`.

**`KeysImport`.** The file holds a 32-byte seed. With `create` 1 and no file,
the bridge makes a seed from the operating system and writes the file (mode
0600\) before it answers. It reads everything the caller said before it makes
a file. A new key file never replaces one that is there: if another caller
made the file first, that file's key is the key and `created` is 0. If the
store refuses the key of a new file, the file is removed. The seed goes to
the store of the bridge and is not given to the caller. The path follows the policy of `ReadFile` and
`WriteFile`, as do the paths of `Persist` and `Remove`.

**`KeysStep`.** `[Prepare, version]` and `[Retire, version]` give a proposal,
whose checkpoint is the manifest: write it with `Persist`, then `[Commit, incarnation, revision]`. `[Delete, version]` gives 0. libmesa closes the
engine for each change of the manifest: after a `Retire` is committed,
`Prepare`, `Commit` and `KeysSync` the active version again. `[Snapshot]`
gives `[phase, revision, active version or 0, pending token or 0, optional deadline]`; phase is 0 quiescent, 1 prepared, 2 committed, 3 active. The
bridge gives no signature outside the engine: the engine signs each page
that it serves, and nothing else is signed.

**`EngineSpace`.** What this world and one accepted peer share stays in the
engine. `[SealPath, peer_id, path]` gives the sealed path: the two worlds get
the same one, so a reader can ask for it, and nobody else can make or read it.
`[OpenPath, peer_id, sealed]` gives `[path]`, or 0 when the peer did not seal
it. `[Encrypt, peer_id, sealed_path, bytes]` gives the bytes encrypted under
that sealed path. `[Decrypt, peer_id, sealed_path, bytes]` gives `[bytes]`, or
0\. `[CarrierPath, peer_id, name, peer_life]` gives the path of a small page that carries a poke to that peer (see First contact). Encrypted bytes carry no check of their own: read them with `ReadPrivate`,
which Mesa authenticates, and then decrypt. The operation fails while the
engine is closed or Mesa does not serve the peer.

**`PacketNames`.** For a caller that looks at a packet before its engine. A
name is `[publisher, rift, path]`. Kind 0 is a Peek with its name, 1 a Page
with its name, 2 a Poke with its `ack` name and then its payload name. 0 when
the bytes are not a Mesa-v1 packet. Nothing is checked: a name read this way
is only a hint.

**`NamePass` and `Prefix`.** A world's name comes from its first key and its
domain (suite C): `NamePass` gives the pass for those and the 128-bit name the
pass binds. A later key changes the pass and not the name. The pass has no
evidence, and the name alone proves nothing about the live key after the
first. `Prefix` gives the prefix of a world's names in the form every
Mesa-v1 peer of this profile uses, `/<name>//1/`.

**First contact.** After `EndpointContact`, a packet from an address that is
not a route is no longer just dropped. `mesa-urbit`'s contact driver takes it:
when it is a poke for this world from a 128-bit name, under a path of the
profile's form for one peer (`[CarrierPath, peer_id, name, peer_life]` of
`EngineSpace` gives such a path), the driver asks the sending address for a
proof, at `ProofPath` of this world. The sender binds `ProofPage` there as a
public page, and its engine signs it. The driver checks that the pass in the
proof gives the sender's name and that the key in the pass signed the page.
`Receive` then gives the stranger in its fifth field, as a knock:
`[name, life, public_key, pass, host, port]`. Nothing of a stranger reaches the
caller as a packet. A knock shows that the key signed for the name at that
moment. It accepts nobody: the caller accepts a peer with `AuthorityStep`, as
for any peer. After the knock the driver forgets the stranger, so its place is
free and it is asked again if it pokes again. `[Advance, tick]` of
`EndpointStep` gives the driver the time, for its retries and for the end of a
wait. Until the first `Advance` after `EndpointContact`, a stranger's packet
is dropped and counted in `discarded`. The world that speaks first needs
the other world's key beforehand; the driver does not fetch one.

## Records and enums

All byte and text fields use bars. Limits are positional records, not optional
field maps.

- `wire_limits`: `[max_packet, max_path, max_fragment]`, or `[]` for libmesa's
  datagram defaults.
- `core_config`: `[wire_limits, bloq, max_peers, max_bindings, max_binding_bytes, max_read_bytes, max_reassembly_bytes, max_unverified_bytes, max_reads, max_fragments, window, retry_after, read_timeout, max_attempts]`.
- `pki_limits`: `[domains, peers, history, evidence_bytes, checkpoint_bytes]`.
- A record of an engine: `[ReadFinished, request_id, status, bytes or error text]`
  (status 0: the page), `[Dropped, diagnostic text]`, `[SetTimer, optional_tick]`,
  and, when no Endpoint was given, `[Send, peer_id, attachment, packet_bytes]`.
- A wait number stands for an endpoint's socket, for the actor that waits for
  packets. It is not a descriptor of the operating system. A number is given
  once: after its endpoint closes, a wait in progress ends with 2 and every
  later wait gives 2.
- `Persist` and a new key file write to a file of their own beside the target,
  named `<target>.<process>.<count>.partial`, and then give it the target's
  name. A link is not followed and a file that is there is not reused. A stop
  in the middle of a write can leave one such file behind; it is never read.
- Time values are libmesa ticks that the caller gives. The bridge makes no
  clock and no timer thread.
- Diagnostic text is for display; do not parse it as a stable enum.
