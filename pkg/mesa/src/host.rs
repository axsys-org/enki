//! Running libmesa directly: an engine that never sees the
//! caller's seed and takes events in batches, one UDP endpoint for all peers,
//! the peers' keys (`mesa-jael` over `mesa-pki`) and the caller's own keys
//! (`mesa-keys`).
//!
//! One actor calls an engine, its endpoint, its authority and its keys.
//! libmesa needs one caller at a time, and a handle does not move between
//! actors. A waiting actor holds only a number for the socket.
use crate::{
    object::*,
    value::{Result, Value as V, err},
};
use mesa_core::{
    self as core, Attachment, KeyHandle, PeerId, PreconfiguredPeer, credentials::SendGate,
    policy::TransferPolicy, protection::SignedPublic,
};
use mesa_jael::{self as jael, Jael};
use mesa_keys as keys;
use mesa_pki as pki;
use mesa_transport::{UdpEndpoint, Unrouted};
use mesa_urbit::{admission::ProofProfile, contact};
use std::{
    collections::BTreeMap,
    io::{Read, Write},
    net::{SocketAddr, ToSocketAddrs, UdpSocket},
    os::{fd::AsRawFd, unix::fs::OpenOptionsExt},
    path::Path,
    sync::atomic::{AtomicU64, Ordering},
};
use zeroize::Zeroizing;

/// Keeps the output of one batch under the bridge's reply limit. A batch
/// stops after the event that passes this size, and the caller sends the rest
/// again.
const BATCH_BYTES: usize = 8 << 20;
const BATCH_EVENTS: usize = 256;
/// A world has one key object. A new key is a new version of it.
const BACKEND: u128 = 1;
const OBJECT: u128 = 1;

fn slots(h: &mut Handles) -> impl Iterator<Item = Option<&mut Object>> {
    h.iter_mut().map(Option::as_mut)
}
macro_rules! want {
    ($o:expr, $v:ident) => {
        match $o {
            Some(Object::$v(x)) => x,
            _ => return Err(concat!("expected ", stringify!($v)).into()),
        }
    };
}
fn endpoint_of(o: Option<&mut Object>) -> Result<Option<&mut UdpEndpoint>> {
    match o {
        None => Ok(None),
        Some(Object::Endpoint(e)) => Ok(Some(&mut e.endpoint)),
        _ => Err("expected Endpoint".into()),
    }
}
fn empty(v: &V) -> bool {
    matches!(v, V::Nat(b) if b.is_empty())
}
fn optional(t: Option<u64>) -> V {
    t.map_or(V::num(0), |t| V::row([V::num(t as u128)]))
}
fn entropy() -> Result<Zeroizing<[u8; 32]>> {
    let mut out = Zeroizing::new([0u8; 32]);
    std::fs::File::open("/dev/urandom")
        .and_then(|mut f| f.read_exact(&mut out[..]))
        .map_err(err)?;
    Ok(out)
}
static PARTIAL: AtomicU64 = AtomicU64::new(0);
/// When this returns, the bytes are in the file and the file's name is in its
/// folder. If the process stops midway, the old file or the new one is there,
/// never part of one.
///
/// The bytes go first to a file of their own beside the target. That file is
/// always made new: its name is not used twice, a link under that name is not
/// followed, and a file already there is not written to, so it has the mode
/// asked for. With `replace` the new file takes the target's name. Without
/// it the target must not be there: a file that another caller made first
/// stays, and the error is `AlreadyExists`.
fn persist(path: &str, bytes: &[u8], mode: u32, replace: bool) -> std::io::Result<()> {
    use std::io::{Error, ErrorKind};
    let target = Path::new(path);
    let folder = target
        .parent()
        .ok_or_else(|| Error::new(ErrorKind::InvalidInput, "path has no folder"))?;
    let (mut f, partial) = (0..64)
        .find_map(|_| {
            let partial = format!(
                "{path}.{}.{}.partial",
                std::process::id(),
                PARTIAL.fetch_add(1, Ordering::Relaxed)
            );
            match std::fs::OpenOptions::new()
                .write(true)
                .create_new(true)
                .mode(mode)
                .custom_flags(libc::O_NOFOLLOW)
                .open(&partial)
            {
                Err(e) if e.kind() == ErrorKind::AlreadyExists => None,
                made => Some(made.map(|f| (f, partial))),
            }
        })
        .unwrap_or_else(|| Err(Error::new(ErrorKind::AlreadyExists, "no free partial file")))?;
    let written = (|| {
        f.write_all(bytes)?;
        f.sync_all()?;
        drop(f);
        if replace {
            std::fs::rename(&partial, target)?;
        } else {
            std::fs::hard_link(&partial, target)?;
            std::fs::remove_file(&partial)?;
        }
        std::fs::File::open(folder)?.sync_all()
    })();
    if written.is_err() {
        let _ = std::fs::remove_file(&partial);
    }
    written
}
/// The seed in a key file.
fn seed_of(path: &str) -> std::io::Result<Result<Zeroizing<[u8; 32]>>> {
    let held = Zeroizing::new(std::fs::read(path)?);
    Ok(<[u8; 32]>::try_from(&held[..])
        .map(Zeroizing::new)
        .map_err(|_| "the key file does not hold 32 bytes".into()))
}

/// A send goes to the endpoint in the same call that made it, under the
/// engine's send gate. So a packet made with an old credential is never sent
/// after the credential changes. Without an endpoint the caller gets the
/// bytes.
fn records(
    actions: Vec<core::Action>,
    gate: &SendGate,
    mut endpoint: Option<&mut UdpEndpoint>,
) -> (V, usize) {
    let mut bytes = 0;
    let rows = actions
        .into_iter()
        .map(|a| match (a, endpoint.as_deref_mut()) {
            (
                core::Action::Send {
                    peer,
                    attachment,
                    bytes,
                },
                Some(e),
            ) => {
                let head = [V::num(peer.0), V::num(attachment.0 as u128)];
                match e.send_fenced(&gate.packet(peer, attachment, bytes.into())) {
                    Ok(sent) => V::row(
                        [V::text("Sent")]
                            .into_iter()
                            .chain(head)
                            .chain([V::num(!sent as u128)]),
                    ),
                    Err(x) => V::row(
                        [V::text("Unsent")]
                            .into_iter()
                            .chain(head)
                            .chain([V::text(err(x))]),
                    ),
                }
            }
            (a, _) => {
                bytes += match &a {
                    core::Action::Send { bytes, .. }
                    | core::Action::ReadFinished {
                        result: Ok(bytes), ..
                    } => bytes.len(),
                    _ => 0,
                };
                crate::engine::action(a)
            }
        })
        .collect::<Vec<_>>();
    (V::row(rows), bytes)
}
fn outcome<E: std::fmt::Debug>(
    r: std::result::Result<Vec<core::Action>, E>,
    gate: &SendGate,
    endpoint: Option<&mut UdpEndpoint>,
) -> (V, usize) {
    match r {
        Ok(actions) => {
            let (rows, bytes) = records(actions, gate, endpoint);
            (V::row([V::num(0), rows]), bytes)
        }
        Err(e) => (V::row([V::num(1), V::text(err(e))]), 0),
    }
}

fn address(v: &V) -> Result<SocketAddr> {
    v.str()?.parse().map_err(err)
}
enum Wire {
    SetRoute(PeerId, u64, u64, Option<SocketAddr>),
    Send(PeerId, Attachment, Vec<u8>),
    Receive(usize),
    Advance(u64),
}
fn wire(c: &V) -> Result<Wire> {
    Ok(match c.at(0)?.str()? {
        "SetRoute" => Wire::SetRoute(
            PeerId(c.at(1)?.n()?),
            c.at(2)?.u()?,
            c.at(3)?.u()?,
            if empty(c.at(4)?) {
                None
            } else {
                Some(address(c.at(4)?)?)
            },
        ),
        "Send" => Wire::Send(
            PeerId(c.at(1)?.n()?),
            Attachment(c.at(2)?.u()?),
            c.at(3)?.bar()?.to_vec(),
        ),
        "Receive" => Wire::Receive(c.at(1)?.size()?),
        "Advance" => Wire::Advance(c.at(1)?.u()?),
        _ => return Err("unknown endpoint command".into()),
    })
}

/// The most strangers the contact driver talks to at one time.
const HINTS: usize = 64;
/// Does what the contact driver asks: its packets go to the address they are
/// for. A stranger whose proof it screened comes back as a knock:
/// `[name, life, public_key, pass, host, port]`. The proof shows that the key
/// signed for the name. It does not show that the key is current, and the
/// caller decides whether the stranger becomes a peer.
fn contacted(e: &mut Endpoint, actions: Vec<contact::Action>, from: Option<SocketAddr>) -> Vec<V> {
    let mut knocks = Vec::new();
    for a in actions {
        match a {
            contact::Action::Send { packet } => {
                if let Some(to) = e.hints.get(&packet.attachment().0).copied() {
                    let endpoint = &mut e.endpoint;
                    let _ = packet
                        .submit(|_, _, bytes| bytes.with_bytes(|b| endpoint.send_to_hint(to, b)));
                }
            }
            contact::Action::Verify { token, candidate } => {
                // The knock ends the driver's part: the caller decides, and a
                // route is how it accepts. So the driver forgets the stranger
                // now. Its place is free for the next one, and the same
                // stranger is heard again if it speaks from another address.
                if let Some(c) = e.contact.as_mut() {
                    let _ = c.cancel(token);
                }
                if let Some(address) = from {
                    knocks.push(V::row([
                        V::num(candidate.peer),
                        V::num(candidate.life as u128),
                        V::bytes(candidate.public_key),
                        V::bytes(candidate.evidence.to_vec()),
                        V::text(address.ip().to_string()),
                        V::num(address.port() as u128),
                    ]));
                }
            }
            _ => {}
        }
    }
    if let Some(c) = &e.contact {
        let active = c.routes();
        e.hints.retain(|id, _| active.contains(&Attachment(*id)));
    }
    knocks
}
/// A packet from an address that is not a route. Without a contact driver it
/// is dropped. With one, the driver asks that address for a proof, or screens
/// the proof it sent. `None`: the packet was dropped.
fn stranger(e: &mut Endpoint, source: SocketAddr, bytes: Vec<u8>) -> Option<Vec<V>> {
    e.contact.as_ref()?;
    if !e.ticked {
        return None;
    }
    let route = match e.hints.iter().find(|(_, s)| **s == source) {
        Some((route, _)) => *route,
        None => {
            if e.hints.len() >= HINTS {
                return None;
            }
            let route = e.next;
            e.next += 1;
            e.hints.insert(route, source);
            route
        }
    };
    let actions = e
        .contact
        .as_mut()?
        .receive(Attachment(route), &bytes.into());
    // A packet the driver refuses still goes through `contacted`, which
    // drops the hint that was made for it.
    let heard = actions.is_ok();
    let knocks = contacted(e, actions.unwrap_or_default(), Some(source));
    heard.then_some(knocks)
}
fn candidate(v: &V) -> Result<pki::Candidate> {
    Ok(pki::Candidate {
        peer: v.at(0)?.n()?,
        domain: v.at(1)?.str()?.into(),
        life: v.at(2)?.u()?.try_into().map_err(err)?,
        rift: v.at(3)?.u()?.try_into().map_err(err)?,
        public_key: v.at(4)?.fixed()?,
        evidence: v.at(5)?.bar()?.to_vec().into(),
    })
}
enum Rule {
    Advance(u64),
    Register(String, u64, u64),
    Ready(String, bool, bool),
    Accept(u64, pki::Candidate),
    Block(u128, bool),
    Commit(pki::Token),
}
fn rule(c: &V) -> Result<Rule> {
    Ok(match c.at(0)?.str()? {
        "Advance" => Rule::Advance(c.at(1)?.u()?),
        "Register" => Rule::Register(c.at(1)?.str()?.into(), c.at(2)?.u()?, c.at(3)?.u()?),
        "Ready" => Rule::Ready(c.at(1)?.str()?.into(), c.at(2)?.bool()?, c.at(3)?.bool()?),
        "Accept" => Rule::Accept(c.at(1)?.u()?, candidate(c.at(2)?)?),
        "Block" => Rule::Block(c.at(1)?.n()?, c.at(2)?.bool()?),
        "Commit" => Rule::Commit(pki::Token {
            incarnation: c.at(1)?.n()?,
            revision: c.at(2)?.u()?,
        }),
        _ => return Err("unknown authority command".into()),
    })
}
/// `mesa-jael` holds the accepted identity of each peer, the domains and every
/// key change. It accepts a point one way only: `resolve` makes a verification
/// request and a verifier completes it. There is no verifier yet, so the
/// caller is the verifier of each domain it registered, and the bridge
/// completes the request in the same call. A key the caller names therefore
/// goes through the same path, with the same refusals, as evidence a peer
/// will one day send.
fn decide(j: &mut Jael, r: Rule) -> std::result::Result<(), pki::Error> {
    match r {
        // The time only resets mesa-jael's per-second request count. A host
        // clock that steps back must not stop the caller from naming a key:
        // the count just resets later.
        Rule::Advance(now) => {
            let _ = j.advance(now);
        }
        Rule::Register(domain, expected, generation) => {
            j.register(&domain, expected, generation)?;
        }
        Rule::Ready(domain, available, ready) => {
            let provider = j.authority().provider(&domain)?;
            j.set_status(&domain, provider, pki::ProviderStatus { available, ready })?;
        }
        Rule::Accept(expected, c) => {
            if j.authority().revision(c.peer) != expected {
                return Err(pki::Error::Stale);
            }
            let domain = c.domain.clone();
            let ticket = j
                .resolve(c)?
                .into_iter()
                .find_map(|a| match a {
                    jael::Action::Verify { ticket, .. } => Some(ticket),
                    _ => None,
                })
                .ok_or(pki::Error::Busy)?;
            let accept = jael::Verdict::Accept {
                sponsor: None,
                fief: None,
            };
            // A request that is refused must not stay: the same point would
            // then find it there and be refused as busy.
            if let Err(e) = j.complete(&domain, ticket, accept) {
                let _ = j.cancel(ticket.request);
                return Err(e);
            }
        }
        Rule::Block(peer, blocked) => {
            j.operator_block(peer, blocked)?;
        }
        Rule::Commit(token) => {
            j.commit(token)?;
        }
    }
    Ok(())
}
fn proposed(incarnation: u128, revision: u64, base: u64, checkpoint: &pki::Buffer) -> V {
    V::row([
        V::row([V::num(incarnation), V::num(revision as u128)]),
        V::num(base as u128),
        V::bytes(checkpoint.to_vec()),
    ])
}
fn reference(v: &V) -> Result<keys::KeyRef> {
    Ok(keys::KeyRef {
        backend: BACKEND,
        object: OBJECT,
        version: v.u()?,
    })
}
/// An event of `EngineStep`. A prefix is given to the engine's protection,
/// which is not an event of the engine.
enum Step<'a> {
    Core(core::Event<'a>),
    Namespace(PeerId, Vec<u8>),
}
/// The most bytes of a path on the Mesa-v1 wire.
const PATH_BYTES: usize = 320;

pub fn dispatch(op: &str, h: &mut Handles, d: &V) -> Result<Output> {
    if h.iter().any(Option::is_none) {
        return Err("closed or moved handle".into());
    }
    Ok(match op {
        // The engine starts closed, with a key nothing else holds. It signs
        // and sends nothing until `KeysSync` gives it the world's key.
        // libmesa makes its own engines the same way.
        "EngineConfigured" => {
            let config = want!(slots(h).next().flatten(), Config).clone();
            let policy = TransferPolicy::fixed(&config);
            let local =
                PreconfiguredPeer::new(PeerId(d.at(0)?.n()?), d.at(1)?.str()?, 1, 0, KeyHandle(0))
                    .map_err(err)?;
            let key = mesa_crypto::KeyPair::from_seed(&*entropy()?);
            let protection = SignedPublic::new(KeyHandle(0), key, BTreeMap::new());
            let mut engine =
                core::Engine::with_policy(config, local, protection, policy).map_err(err)?;
            engine
                .install_namespace(PeerId(d.at(0)?.n()?), d.at(2)?.bar()?.to_vec())
                .map_err(err)?;
            engine.quiesce().map_err(err)?;
            output(Object::Engine(engine))
        }
        "EngineStep" => {
            let mut it = slots(h);
            let engine = want!(it.next().flatten(), Engine);
            let mut endpoint = endpoint_of(it.next().flatten())?;
            let list = d.at(0)?.list()?;
            if list.len() > BATCH_EVENTS {
                return Err("event batch limit".into());
            }
            let parts = list
                .iter()
                .map(|e| Ok((e.at(0)?.str()?, V::Row(e.list()?[1..].to_vec()))))
                .collect::<Result<Vec<_>>>()?;
            // Read every event before running the first: a malformed event
            // must not lose the results of the events before it.
            let events = parts
                .iter()
                .map(|(tag, rest)| {
                    Ok(match *tag {
                        "Namespace" => {
                            Step::Namespace(PeerId(rest.at(0)?.n()?), rest.at(1)?.bar()?.to_vec())
                        }
                        _ => Step::Core(crate::engine::event(tag, rest)?),
                    })
                })
                .collect::<Result<Vec<_>>>()?;
            let gate = engine.send_gate();
            let mut out = Vec::new();
            let mut total = 0;
            for event in events {
                let result = match event {
                    Step::Core(e) => engine.step(e),
                    Step::Namespace(peer, prefix) => {
                        engine.install_namespace(peer, prefix).map(|()| vec![])
                    }
                };
                let failed = result.is_err();
                let (row, bytes) = outcome(result, &gate, endpoint.as_deref_mut());
                out.push(row);
                total += bytes;
                if failed || total > BATCH_BYTES {
                    break;
                }
            }
            data(V::row([V::row(out), optional(engine.next_timer())]))
        }
        // What this world and one accepted peer share. The key stays in the
        // engine. A sealed path is the same each time, so a reader can ask
        // for it. Encrypted bytes carry no check of their own: read them as
        // a private page, which Mesa authenticates, and then decrypt.
        "EngineSpace" => {
            let engine = want!(slots(h).next().flatten(), Engine);
            let space = engine.private_space(PeerId(d.at(1)?.n()?)).map_err(err)?;
            let paths = PATH_BYTES;
            data(match d.at(0)?.str()? {
                "SealPath" => V::bytes(space.seal_path(d.at(2)?.bar()?, paths).map_err(err)?),
                "OpenPath" => space
                    .open_path(d.at(2)?.bar()?, paths)
                    .map_or(V::num(0), |p| V::row([V::bytes(&p[..])])),
                // The path a poke's page travels under, in the form of the
                // profile's pages for one peer: a world that does not know
                // the sender yet takes a poke of this form as a knock.
                "CarrierPath" => {
                    let sealed = space.seal_path(d.at(2)?.bar()?, paths).map_err(err)?;
                    V::bytes(
                        mesa_urbit::path::private(
                            engine.local_view().life,
                            d.at(1)?.n()?,
                            d.at(3)?.u()?.try_into().map_err(err)?,
                            &sealed,
                        )
                        .map_err(err)?,
                    )
                }
                "Encrypt" => V::bytes(
                    space
                        .encrypt(d.at(2)?.bar()?, d.at(3)?.bar()?, crate::value::LIMIT)
                        .map_err(err)?,
                ),
                "Decrypt" => space
                    .decrypt(d.at(2)?.bar()?, d.at(3)?.bar()?, crate::value::LIMIT)
                    .map_or(V::num(0), |m| V::row([V::bytes(&m[..])])),
                _ => return Err("unknown space command".into()),
            })
        }
        "Endpoint" => {
            let socket = UdpSocket::bind(address(d.at(0)?)?).map_err(err)?;
            let second = socket.try_clone().map_err(err)?;
            let endpoint =
                UdpEndpoint::new(socket, d.at(1)?.size()?, d.at(2)?.size()?).map_err(err)?;
            output(Object::Endpoint(Endpoint {
                endpoint,
                waiter: waiter_open(second).map_err(err)?,
                contact: None,
                hints: BTreeMap::new(),
                next: 1,
                ticked: false,
            }))
        }
        "EndpointSocket" => {
            let e = want!(slots(h).next().flatten(), Endpoint);
            data(V::row([
                V::text(e.endpoint.local_addr().map_err(err)?.to_string()),
                V::num(e.waiter as u128),
            ]))
        }
        // Makes the endpoint hear strangers. A packet from an address that is
        // not a route was dropped before. Now a stranger that pokes this
        // world is asked for a proof of its name, and a proof that holds
        // comes back from `Receive` as a knock.
        "EndpointContact" => {
            let e = want!(slots(h).next().flatten(), Endpoint);
            let profile = ProofProfile {
                local: d.at(0)?.n()?,
                life: d.at(1)?.u()?.try_into().map_err(err)?,
                local_rift: 0,
                rift: 0,
                domain: d.at(2)?.str()?.into(),
                historical_life_one: false,
            };
            let config = contact::Config {
                timeout: d.at(4)?.u()?,
                ..Default::default()
            };
            e.contact = Some(contact::Contact::new(config, profile, d.at(3)?.n()?).map_err(err)?);
            e.hints.clear();
            e.ticked = false;
            data(V::num(0))
        }
        "EndpointStep" => {
            let e = want!(slots(h).next().flatten(), Endpoint);
            if d.at(0)?.list()?.len() > BATCH_EVENTS {
                return Err("command batch limit".into());
            }
            // Read every command before running the first: a receive takes
            // packets off the socket, and they must reach the caller.
            let commands = d
                .at(0)?
                .list()?
                .iter()
                .map(wire)
                .collect::<Result<Vec<_>>>()?;
            let mut out = Vec::new();
            for c in commands {
                out.push(match c {
                    Wire::SetRoute(peer, expected, generation, hop) => {
                        match e.endpoint.set_route(peer, expected, generation, hop) {
                            Ok(()) => V::row([V::num(0)]),
                            Err(x) => V::row([V::num(1), V::text(err(x))]),
                        }
                    }
                    Wire::Send(peer, attachment, bytes) => {
                        match e.endpoint.send(peer, attachment, &bytes) {
                            Ok(sent) => V::row([V::num(0), V::num(!sent as u128)]),
                            Err(x) => V::row([V::num(1), V::text(err(x))]),
                        }
                    }
                    Wire::Advance(now) => {
                        e.ticked = true;
                        let actions = e
                            .contact
                            .as_mut()
                            .and_then(|c| c.advance(now).ok())
                            .unwrap_or_default();
                        contacted(e, actions, None);
                        V::row([V::num(0)])
                    }
                    Wire::Receive(attempts) if attempts > 64 => {
                        V::row([V::num(1), V::text("receive limit")])
                    }
                    Wire::Receive(attempts) => {
                        let mut packets = Vec::new();
                        let mut knocks = Vec::new();
                        let mut discarded = 0u128;
                        let mut failure = V::num(0);
                        for _ in 0..attempts {
                            match e.endpoint.receive_unrouted() {
                                Err(x) => {
                                    failure = V::text(err(x));
                                    break;
                                }
                                Ok(Unrouted::Idle) => break,
                                Ok(Unrouted::Discarded) => discarded += 1,
                                Ok(Unrouted::Packet {
                                    installed: Some((peer, attachment)),
                                    bytes,
                                    ..
                                }) => packets.push(V::row([
                                    V::num(peer.0),
                                    V::num(attachment.0 as u128),
                                    V::bytes(bytes),
                                ])),
                                Ok(Unrouted::Packet {
                                    source,
                                    installed: None,
                                    bytes,
                                }) => match stranger(e, source, bytes) {
                                    Some(found) => knocks.extend(found),
                                    None => discarded += 1,
                                },
                            }
                        }
                        V::row([
                            V::num(0),
                            V::row(packets),
                            V::num(discarded),
                            failure,
                            V::row(knocks),
                        ])
                    }
                });
            }
            data(V::row(out))
        }
        // 0: the time passed. 1: the socket can be read. 2: the endpoint of
        // this number is closed, and the caller must not wait on it again.
        // A wait in progress ends when the endpoint closes.
        "WaitReadable" => {
            let number = d.at(0)?.u()?;
            let wait = d.at(1)?.u()?.min(60_000) as i32;
            let Some(w) = waiter(number) else {
                return Ok(data(V::num(2)));
            };
            let mut p = [w.socket.as_raw_fd(), w.closed.as_raw_fd()].map(|fd| libc::pollfd {
                fd,
                events: libc::POLLIN,
                revents: 0,
            });
            // SAFETY: two live pollfds, and `w` keeps both descriptors open;
            // poll reads and writes only that array.
            let ready = unsafe { libc::poll(p.as_mut_ptr(), 2, wait) };
            data(V::num(if ready < 0 {
                let e = std::io::Error::last_os_error();
                if e.kind() != std::io::ErrorKind::Interrupted {
                    return Err(err(e));
                }
                0
            } else if ready == 0 {
                0
            } else if p[1].revents != 0 || p[0].revents & libc::POLLIN == 0 {
                2
            } else {
                1
            }))
        }
        "Resolve" => {
            let port: u16 = d.at(1)?.u()?.try_into().map_err(err)?;
            let found = (d.at(0)?.str()?, port).to_socket_addrs().map_err(err)?;
            data(V::row(found.take(16).map(|a| V::text(a.to_string()))))
        }
        "Authority" => {
            let incarnation = d.at(0)?.n()?;
            let limits = match d.at(2)? {
                l if empty(l) => pki::Limits::default(),
                l => pki::Limits {
                    domains: l.at(0)?.size()?,
                    peers: l.at(1)?.size()?,
                    history: l.at(2)?.size()?,
                    evidence_bytes: l.at(3)?.size()?,
                    checkpoint_bytes: l.at(4)?.size()?,
                },
            };
            let config = jael::Config {
                authority: limits,
                // The caller names a key for every one of its peers at once.
                dispatches: 256,
                ..Default::default()
            };
            output(Object::Authority(
                match d.at(1)? {
                    c if empty(c) => Jael::new(config, incarnation),
                    c => Jael::restore(config, incarnation, &c.bar()?.to_vec().into()),
                }
                .map_err(err)?,
            ))
        }
        // A command the authority refuses ends the batch. Each proposal
        // replaces the one before and holds all its changes, so the caller
        // needs only the last one: `pending`.
        "AuthorityStep" => {
            let a = want!(slots(h).next().flatten(), Authority);
            if d.at(0)?.list()?.len() > 64 {
                return Err("command batch limit".into());
            }
            let rules = d
                .at(0)?
                .list()?
                .iter()
                .map(rule)
                .collect::<Result<Vec<_>>>()?;
            let mut out = Vec::new();
            for r in rules {
                let result = decide(a, r);
                let failed = result.is_err();
                out.push(match result {
                    Ok(()) => V::row([V::num(0)]),
                    Err(e) => V::row([V::num(1), V::text(err(e))]),
                });
                if failed {
                    break;
                }
            }
            let pending = a.authority().pending().map_or(V::num(0), |p| {
                proposed(
                    p.token.incarnation,
                    p.token.revision,
                    p.base_revision,
                    &p.checkpoint,
                )
            });
            data(V::row([V::row(out), pending]))
        }
        "AuthorityPeer" => {
            let a = want!(slots(h).next().flatten(), Authority).authority();
            let peer = d.at(0)?.n()?;
            let point = a.peer(peer).map_or(V::num(0), |p| {
                let c = &p.point.candidate;
                V::row([
                    V::text(&c.domain),
                    V::num(c.life as u128),
                    V::num(c.rift as u128),
                    V::bytes(c.public_key),
                    V::num(p.point.provider_generation as u128),
                ])
            });
            let policy = a.policy(peer).map_or(V::num(0), |p| {
                V::row(
                    [
                        p.ordinary(),
                        p.operator_blocked,
                        p.withdrawn,
                        p.domain_active,
                        p.ready,
                        p.committed,
                        p.revalidated,
                    ]
                    .map(|b| V::num(b as u128)),
                )
            });
            data(V::row([V::num(a.revision(peer) as u128), point, policy]))
        }
        "AuthoritySync" => {
            let mut it = slots(h);
            let a = want!(it.next().flatten(), Authority).authority();
            let engine = want!(it.next().flatten(), Engine);
            let mut endpoint = endpoint_of(it.next().flatten())?;
            if d.at(0)?.list()?.len() > BATCH_EVENTS {
                return Err("peer batch limit".into());
            }
            let peers = d
                .at(0)?
                .list()?
                .iter()
                .map(V::n)
                .collect::<Result<Vec<_>>>()?;
            let gate = engine.send_gate();
            let rows = peers
                .into_iter()
                .map(|p| outcome(a.sync_peer(engine, p), &gate, endpoint.as_deref_mut()).0)
                .collect::<Vec<_>>();
            data(V::row([V::row(rows), optional(engine.next_timer())]))
        }
        "Keys" => {
            let config = keys::Config {
                peer: d.at(0)?.n()?,
                domain: d.at(1)?.str()?.into(),
                incarnation: d.at(2)?.n()?,
                host_epoch: d.at(3)?.n()?,
                history: 8,
                operations: 16,
                timeout: d.at(4)?.u()?,
                checkpoint_bytes: 1 << 20,
            };
            let activation = match d.at(5)? {
                r if empty(r) => keys::Activation::new(config),
                r => keys::Activation::restore(
                    config,
                    &r.at(0)?.bar()?.to_vec().into(),
                    r.at(1)?.u()?,
                ),
            }
            .map_err(err)?;
            output(Object::Keys(Keys {
                store: keys::SoftwareStore::new(8, 8).map_err(err)?,
                activation,
            }))
        }
        // The seed goes from the file into the bridge's store. The caller
        // gets only the public key. Everything the caller said is read
        // before a file is made. A new key file never takes the place of
        // one that is there: if another caller made it first, its key is
        // the key. A new file whose key the store refuses is removed.
        "KeysImport" => {
            let k = want!(slots(h).next().flatten(), Keys);
            let path = d.at(0)?.str()?;
            let o = d.at(1)?;
            let version = reference(o.at(0)?)?;
            let life = o.at(1)?.u()?.try_into().map_err(err)?;
            let rift = o.at(2)?.u()?.try_into().map_err(err)?;
            let (seed, created) = match seed_of(path) {
                Ok(held) => (held?, false),
                Err(e) if e.kind() == std::io::ErrorKind::NotFound && o.at(3)?.bool()? => {
                    let fresh = entropy()?;
                    match persist(path, &fresh[..], 0o600, false) {
                        Ok(()) => (fresh, true),
                        Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => {
                            (seed_of(path).map_err(err)??, false)
                        }
                        Err(e) => return Err(err(e)),
                    }
                }
                Err(e) => return Err(err(e)),
            };
            let public = *mesa_crypto::KeyPair::from_seed(&seed)
                .public_key()
                .as_bytes();
            let config = k.activation.config();
            let point = pki::Candidate {
                peer: config.peer,
                domain: config.domain.clone(),
                life,
                rift,
                public_key: public,
                evidence: Default::default(),
            };
            let imported = keys::Material::from_seed(point, &seed)
                .map_err(err)
                .and_then(|m| k.store.import(version, m).map_err(err));
            if let Err(e) = imported {
                if created {
                    let _ = std::fs::remove_file(path);
                }
                return Err(e);
            }
            data(V::row([V::bytes(public), V::num(created as u128)]))
        }
        "KeysStep" => {
            let mut it = slots(h);
            let k = want!(it.next().flatten(), Keys);
            let a = want!(it.next().flatten(), Authority).authority();
            let token = |v: &V| -> Result<keys::Token> {
                Ok(keys::Token {
                    incarnation: v.at(1)?.n()?,
                    revision: v.at(2)?.u()?,
                })
            };
            let offer = |p: keys::Proposal| {
                proposed(
                    p.token.incarnation,
                    p.token.revision,
                    p.base_revision,
                    &p.checkpoint,
                )
            };
            data(match d.at(0)?.str()? {
                "Prepare" => offer(
                    k.activation
                        .prepare(a, &k.store, reference(d.at(1)?)?, None)
                        .map_err(err)?,
                ),
                "Commit" => {
                    k.activation.commit(a, &k.store, token(d)?).map_err(err)?;
                    V::num(0)
                }
                "Retire" => offer(k.activation.retire(a, reference(d.at(1)?)?).map_err(err)?),
                "Delete" => {
                    k.activation
                        .delete_retired(&mut k.store, reference(d.at(1)?)?)
                        .map_err(err)?;
                    V::num(0)
                }
                "Snapshot" => {
                    let s = k.activation.snapshot();
                    V::row([
                        V::num(match s.phase {
                            keys::Phase::Quiescent => 0,
                            keys::Phase::Prepared => 1,
                            keys::Phase::Committed => 2,
                            keys::Phase::Active => 3,
                        }),
                        V::num(s.manifest.revision as u128),
                        s.manifest
                            .active
                            .map_or(V::num(0), |c| V::num(c.reference.version as u128)),
                        s.pending.map_or(V::num(0), |t| {
                            V::row([V::num(t.incarnation), V::num(t.revision as u128)])
                        }),
                        optional(s.deadline),
                    ])
                }
                _ => return Err("unknown keys command".into()),
            })
        }
        "KeysSync" => {
            let mut it = slots(h);
            let k = want!(it.next().flatten(), Keys);
            let a = want!(it.next().flatten(), Authority).authority();
            let engine = want!(it.next().flatten(), Engine);
            let endpoint = endpoint_of(it.next().flatten())?;
            let gate = engine.send_gate();
            let result = k.activation.sync_core(a, &k.store, engine);
            let (row, _) = outcome(result, &gate, endpoint);
            data(V::row([row, optional(engine.next_timer())]))
        }
        "Persist" => {
            persist(d.at(0)?.str()?, d.at(1)?.bar()?, 0o644, true).map_err(err)?;
            data(V::num(0))
        }
        // When this returns, the file is gone and its folder knows it. A
        // missing file is not an error: the caller may ask again after a
        // stop.
        "Remove" => {
            let target = Path::new(d.at(0)?.str()?);
            match std::fs::remove_file(target) {
                Ok(()) => {}
                Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
                Err(e) => return Err(err(e)),
            }
            std::fs::File::open(target.parent().ok_or("path has no folder")?)
                .and_then(|f| f.sync_all())
                .map_err(err)?;
            data(V::num(0))
        }
        _ => return Err("unknown host operation".into()),
    })
}
