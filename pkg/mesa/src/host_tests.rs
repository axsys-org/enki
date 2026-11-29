//! The raw host embedding, through the same dispatch that PLAN calls.
use super::*;
use crate::value::Value;

const DOMAIN: &str = "shrine-test";
fn n(x: u128) -> V {
    V::num(x)
}
fn b(x: impl AsRef<[u8]>) -> V {
    V::bytes(x)
}
fn t(x: &str) -> V {
    V::text(x)
}
fn r(x: impl IntoIterator<Item = V>) -> V {
    V::row(x)
}
fn attempt(op: &str, slots: &mut [&mut Option<Object>], d: V) -> Result<Output> {
    let mut h: Handles = slots.iter_mut().map(|s| s.take()).collect();
    let out = dispatch(op, &mut h, &d);
    for (s, o) in slots.iter_mut().zip(h) {
        **s = o;
    }
    out
}
fn call(op: &str, slots: &mut [&mut Option<Object>], d: V) -> V {
    attempt(op, slots, d)
        .unwrap_or_else(|e| panic!("{op}: {e}"))
        .0
}
fn make(op: &str, slots: &mut [&mut Option<Object>], d: V) -> (V, Option<Object>) {
    let (v, mut o) = attempt(op, slots, d).unwrap_or_else(|e| panic!("{op}: {e}"));
    assert_eq!(o.len(), 1, "{op}");
    (v, o.pop())
}
fn folder(name: &str) -> String {
    let dir = std::env::temp_dir().join(format!("enki-mesa-{}-{name}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    dir.to_str().unwrap().to_string()
}
/// The prefix of a world's names: what its signatures and MACs are bound to.
fn prefix(id: u128) -> V {
    call("Prefix", &mut [], r([n(id)]))
}
fn point(peer: u128, life: u128, rift: u128, key: &V) -> V {
    r([n(peer), t(DOMAIN), n(life), n(rift), key.clone(), b([])])
}
/// The checkpoint of the pending proposal goes to a file, and then the
/// authority is told: the order that libmesa requires.
fn settle(authority: &mut Option<Object>, file: &str, reply: &V) {
    let pending = reply.at(1).unwrap();
    call(
        "Persist",
        &mut [],
        r([t(file), pending.at(2).unwrap().clone()]),
    );
    let token = pending.at(0).unwrap();
    let done = call(
        "AuthorityStep",
        &mut [authority],
        r([r([r([
            t("Commit"),
            token.at(0).unwrap().clone(),
            token.at(1).unwrap().clone(),
        ])])]),
    );
    assert_eq!(done.at(0).unwrap().at(0).unwrap().at(0).unwrap(), &n(0));
    assert_eq!(done.at(1).unwrap(), &n(0));
}
fn all_accepted(reply: &V) {
    for row in reply.at(0).unwrap().list().unwrap() {
        assert_eq!(row.at(0).unwrap(), &n(0), "{row:?}");
    }
}

struct World {
    id: u128,
    dir: String,
    public: V,
    authority: Option<Object>,
    keys: Option<Object>,
    engine: Option<Object>,
    endpoint: Option<Object>,
    address: V,
    fd: V,
    prefixed: bool,
}
impl Drop for World {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.dir);
    }
}
impl World {
    /// A world with its own key file, and nothing accepted yet.
    fn new(id: u128, name: &str) -> Self {
        Self::made(Some(id), name, None)
    }
    /// A world whose name is the name its key gives: the key is made first.
    fn minted(name: &str, seed: u8) -> Self {
        Self::made(None, name, Some(seed))
    }
    fn made(id: Option<u128>, name: &str, seed: Option<u8>) -> Self {
        let dir = folder(name);
        if let Some(seed) = seed {
            std::fs::write(format!("{dir}/ring"), [seed; 32]).unwrap();
        }
        let id = id.unwrap_or_else(|| {
            let key = b(mesa_crypto::KeyPair::from_seed(&[seed.unwrap(); 32])
                .public_key()
                .as_bytes());
            call("NamePass", &mut [], r([key.clone(), key, t(DOMAIN)]))
                .at(1)
                .unwrap()
                .n()
                .unwrap()
        });
        let (_, authority) = make(
            "Authority",
            &mut [],
            r([n(id % 1000 * 100 + 1), n(0), n(0)]),
        );
        let (_, mut keys) = make(
            "Keys",
            &mut [],
            r([
                n(id),
                t(DOMAIN),
                n(id % 1000 * 100 + 2),
                n(7),
                n(1000),
                n(0),
            ]),
        );
        let imported = call(
            "KeysImport",
            &mut [&mut keys],
            r([t(&format!("{dir}/ring")), r([n(1), n(1), n(0), n(1)])]),
        );
        assert_eq!(imported.at(1).unwrap(), &n(seed.is_none() as u128));
        let (_, config) = make("Config", &mut [], r([]));
        let (_, engine) = make(
            "EngineConfigured",
            &mut [&mut Some(config.unwrap())],
            r([n(id), t(DOMAIN), prefix(id)]),
        );
        let (_, mut endpoint) = make("Endpoint", &mut [], r([t("127.0.0.1:0"), n(1472), n(8)]));
        let made = call("EndpointSocket", &mut [&mut endpoint], r([]));
        Self {
            id,
            dir,
            public: imported.at(0).unwrap().clone(),
            authority,
            keys,
            engine,
            endpoint,
            address: made.at(0).unwrap().clone(),
            fd: made.at(1).unwrap().clone(),
            prefixed: true,
        }
    }
    /// Accept this world's own point and each given peer, make it durable,
    /// activate the key, and open a route to each peer.
    fn open(&mut self, peers: &[(u128, V, V)]) {
        let mut rules = vec![
            r([t("Register"), t(DOMAIN), n(0), n(1)]),
            r([t("Ready"), t(DOMAIN), n(1), n(1)]),
            r([t("Accept"), n(0), point(self.id, 1, 0, &self.public)]),
        ];
        for (id, key, _) in peers {
            rules.push(r([t("Accept"), n(0), point(*id, 1, 0, key)]));
        }
        let reply = call("AuthorityStep", &mut [&mut self.authority], r([r(rules)]));
        all_accepted(&reply);
        settle(
            &mut self.authority,
            &format!("{}/authority", self.dir),
            &reply,
        );
        let offer = call(
            "KeysStep",
            &mut [&mut self.keys, &mut self.authority],
            r([t("Prepare"), n(1)]),
        );
        call(
            "Persist",
            &mut [],
            r([
                t(&format!("{}/manifest", self.dir)),
                offer.at(2).unwrap().clone(),
            ]),
        );
        let token = offer.at(0).unwrap();
        call(
            "KeysStep",
            &mut [&mut self.keys, &mut self.authority],
            r([
                t("Commit"),
                token.at(0).unwrap().clone(),
                token.at(1).unwrap().clone(),
            ]),
        );
        let synced = call(
            "KeysSync",
            &mut [&mut self.keys, &mut self.authority, &mut self.engine],
            r([]),
        );
        assert_eq!(synced.at(0).unwrap().at(0).unwrap(), &n(0), "{synced:?}");
        self.reach(peers);
    }
    /// Accept a peer after the world is open, as when its card is written.
    fn admit(&mut self, peers: &[(u128, V, V)]) {
        let rules = peers
            .iter()
            .map(|(id, key, _)| r([t("Accept"), n(0), point(*id, 1, 0, key)]));
        let reply = call("AuthorityStep", &mut [&mut self.authority], r([r(rules)]));
        all_accepted(&reply);
        settle(
            &mut self.authority,
            &format!("{}/authority", self.dir),
            &reply,
        );
        self.reach(peers);
    }
    /// Give the engine what the authority holds of each peer, the peer's
    /// prefix, and a route to it.
    fn reach(&mut self, peers: &[(u128, V, V)]) {
        for (id, _, address) in peers {
            let synced = call(
                "AuthoritySync",
                &mut [&mut self.authority, &mut self.engine],
                r([r([n(*id)])]),
            );
            all_accepted(&synced);
            if self.prefixed {
                self.step(vec![r([t("Namespace"), n(*id), prefix(*id)])]);
            }
            let routed = call(
                "EndpointStep",
                &mut [&mut self.endpoint],
                r([r([r([t("SetRoute"), n(*id), n(0), n(1), address.clone()])])]),
            );
            assert_eq!(routed.at(0).unwrap().at(0).unwrap(), &n(0), "{routed:?}");
            self.step(vec![r([t("ReplaceAttachment"), n(*id), n(0), n(1), n(1)])]);
        }
    }
    /// Give events to the engine with its endpoint: sends go to the socket.
    /// The answer is each finished read as (id, status, bytes or reason).
    fn step(&mut self, events: Vec<V>) -> Vec<(u128, u128, Vec<u8>)> {
        let reply = call(
            "EngineStep",
            &mut [&mut self.engine, &mut self.endpoint],
            r([r(events)]),
        );
        let mut finished = Vec::new();
        for result in reply.at(0).unwrap().list().unwrap() {
            assert_eq!(result.at(0).unwrap(), &n(0), "{result:?}");
            for record in result.at(1).unwrap().list().unwrap() {
                match record.at(0).unwrap().str().unwrap() {
                    "ReadFinished" => finished.push((
                        record.at(1).unwrap().n().unwrap(),
                        record.at(2).unwrap().n().unwrap(),
                        record.at(3).unwrap().bar().unwrap().to_vec(),
                    )),
                    "Send" => panic!("a send came to the caller though an endpoint was given"),
                    "Unsent" => panic!("{record:?}"),
                    _ => {}
                }
            }
        }
        finished
    }
    /// Take what the socket holds and give it to the engine.
    fn pump(&mut self, now: u128) -> Vec<(u128, u128, Vec<u8>)> {
        let got = call(
            "EndpointStep",
            &mut [&mut self.endpoint],
            r([r([r([t("Receive"), n(64)])])]),
        );
        let got = got.at(0).unwrap();
        assert_eq!(got.at(0).unwrap(), &n(0));
        assert_eq!(got.at(3).unwrap(), &n(0));
        let mut events = vec![r([t("AdvanceTo"), n(now)])];
        for packet in got.at(1).unwrap().list().unwrap() {
            events.push(r([
                t("Receive"),
                packet.at(0).unwrap().clone(),
                packet.at(1).unwrap().clone(),
                packet.at(2).unwrap().clone(),
            ]));
        }
        self.step(events)
    }
}
fn exchange(reader: &mut World, publisher: &mut World, from: u128) -> Vec<(u128, u128, Vec<u8>)> {
    for now in from..from + 400 {
        publisher.pump(now);
        let finished = reader.pump(now);
        if !finished.is_empty() {
            return finished;
        }
        std::thread::sleep(std::time::Duration::from_millis(2));
    }
    panic!("no read finished");
}

#[test]
fn two_worlds_exchange_a_page_over_udp_with_keys_in_custody() {
    let mut a = World::new(1, "udp-a");
    let mut c = World::new(2, "udp-b");
    // The file holds the seed; the caller got the public key only.
    assert_eq!(std::fs::read(format!("{}/ring", a.dir)).unwrap().len(), 32);
    assert_eq!(a.public.bar().unwrap().len(), 32);
    // Before activation the engine takes no read.
    let early = attempt(
        "EngineStep",
        &mut [&mut a.engine],
        r([r([r([t("Read"), n(1), n(2), b("publ/early")])])]),
    )
    .unwrap()
    .0;
    assert_eq!(
        early.at(0).unwrap().at(0).unwrap(),
        &r([n(1), t("Blocked")])
    );
    let (a_peer, c_peer) = (
        (1, a.public.clone(), a.address.clone()),
        (2, c.public.clone(), c.address.clone()),
    );
    a.open(&[c_peer]);
    c.open(&[a_peer]);

    assert_eq!(
        call("EndpointSocket", &mut [&mut a.endpoint], r([])),
        r([a.address.clone(), a.fd.clone()])
    );
    // Nothing has arrived: the wait gives 0 when its time passes.
    assert_eq!(call("WaitReadable", &mut [], r([a.fd.clone(), n(5)])), n(0));
    let payload: Vec<u8> = (0..5000u32).map(|i| (i % 251) as u8).collect();
    c.step(vec![r([t("Bind"), b("publ/page"), b(&payload), r([])])]);
    a.step(vec![r([t("Read"), n(9), n(2), b("publ/page")])]);
    // The ask is on the wire: the publisher's socket can be read.
    assert_eq!(
        call("WaitReadable", &mut [], r([c.fd.clone(), n(2000)])),
        n(1)
    );
    assert_eq!(exchange(&mut a, &mut c, 1), vec![(9, 0, payload.clone())]);

    // What is for one peer: a sealed path and encrypted bytes, bound for that
    // peer alone. Both worlds make the same sealed path, and neither holds
    // the key.
    let space = |w: &mut World, peer: u128, rest: Vec<V>| {
        let mut data = vec![rest[0].clone(), n(peer)];
        data.extend(rest[1..].iter().cloned());
        call("EngineSpace", &mut [&mut w.engine], r(data))
    };
    let sealed = space(&mut c, 1, vec![t("SealPath"), b("priv/page")]);
    assert_eq!(
        sealed,
        space(&mut a, 2, vec![t("SealPath"), b("priv/page")])
    );
    assert_ne!(sealed.bar().unwrap(), b"priv/page");
    assert_eq!(
        space(&mut a, 2, vec![t("OpenPath"), sealed.clone()]),
        r([b("priv/page")])
    );
    assert_eq!(space(&mut a, 2, vec![t("OpenPath"), b("not sealed")]), n(0));
    let secret: Vec<u8> = (0..3000u32).map(|i| (i % 7) as u8).collect();
    let hidden = space(&mut c, 1, vec![t("Encrypt"), sealed.clone(), b(&secret)]);
    assert_ne!(hidden.bar().unwrap()[..secret.len()], secret[..]);
    c.step(vec![r([
        t("Bind"),
        sealed.clone(),
        hidden.clone(),
        r([n(1)]),
    ])]);
    a.step(vec![r([t("ReadPrivate"), n(10), n(2), sealed.clone()])]);
    let got = exchange(&mut a, &mut c, 500);
    assert_eq!(got, vec![(10, 0, hidden.bar().unwrap().to_vec())]);
    assert_eq!(
        space(&mut a, 2, vec![t("Decrypt"), sealed.clone(), b(&got[0].2)]),
        r([b(&secret)])
    );

    // A poke carries two names. A world that looks at the packet before its
    // engine reads them without believing them.
    c.step(vec![r([t("Bind"), b("hint/7"), b([1]), r([n(1)])])]);
    c.step(vec![r([t("Poke"), n(1), b("hint/7"), b("held/3")])]);
    assert_eq!(
        call("WaitReadable", &mut [], r([a.fd.clone(), n(2000)])),
        n(1)
    );
    let got = call(
        "EndpointStep",
        &mut [&mut a.endpoint],
        r([r([r([t("Receive"), n(8)])])]),
    );
    let packet = got.at(0).unwrap().at(1).unwrap().at(0).unwrap();
    let names = call(
        "PacketNames",
        &mut [],
        r([packet.at(2).unwrap().clone(), r([]), t(DOMAIN)]),
    );
    assert_eq!(names.at(0).unwrap(), &n(2));
    assert_eq!(names.at(1).unwrap().at(2).unwrap(), &b("held/3"));
    assert_eq!(names.at(2).unwrap().at(2).unwrap(), &b("hint/7"));
    assert_eq!(
        call(
            "PacketNames",
            &mut [],
            r([b("not a packet"), r([]), t(DOMAIN)])
        ),
        n(0)
    );
}

/// A read ends in failure: the reader gave up or the publisher refused.
fn refused(reader: &mut World, publisher: &mut World, from: u128) -> Vec<(u128, u128, Vec<u8>)> {
    for round in 1..200u128 {
        publisher.pump(from + round * 500);
        let finished = reader.pump(from + round * 500);
        if !finished.is_empty() {
            return finished;
        }
        std::thread::sleep(std::time::Duration::from_millis(2));
    }
    panic!("no read finished");
}

#[test]
fn a_private_page_goes_to_its_peer_only_and_no_prefix_means_no_read() {
    let mut a = World::new(1, "only-a");
    let mut c = World::new(2, "only-c");
    let mut x = World::new(3, "only-x");
    let peer = |w: &World| (w.id, w.public.clone(), w.address.clone());
    let (pa, pc, px) = (peer(&a), peer(&c), peer(&x));
    a.open(&[pc.clone()]);
    c.open(&[pa, px]);
    x.open(&[pc]);
    // For world 1 alone. World 3 is a peer of the publisher too, and asks
    // for the same path both ways.
    c.step(vec![r([t("Bind"), b("for/one"), b("kept"), r([n(1)])])]);
    x.step(vec![r([t("ReadPrivate"), n(1), n(2), b("for/one")])]);
    let got = refused(&mut x, &mut c, 0);
    assert_eq!((got[0].0, got[0].1), (1, 1), "{got:?}");
    x.step(vec![r([t("Read"), n(2), n(2), b("for/one")])]);
    let got = refused(&mut x, &mut c, 200_000);
    assert_eq!((got[0].0, got[0].1), (2, 1), "{got:?}");
    a.pump(400_000);
    a.step(vec![r([t("ReadPrivate"), n(3), n(2), b("for/one")])]);
    assert_eq!(
        exchange(&mut a, &mut c, 400_001),
        vec![(3, 0, b"kept".to_vec())]
    );

    // A world that was given no prefix for a publisher holds none of its
    // pages: a signature is over the prefix.
    let mut y = World::new(4, "only-y");
    let mut z = World::new(5, "only-z");
    let (py, pz) = (peer(&y), peer(&z));
    y.prefixed = false;
    y.open(&[pz]);
    z.open(&[py]);
    z.step(vec![r([t("Bind"), b("publ/open"), b("said"), r([])])]);
    y.step(vec![r([t("Read"), n(4), n(5), b("publ/open")])]);
    let got = refused(&mut y, &mut z, 0);
    assert_eq!((got[0].0, got[0].1), (4, 1), "{got:?}");
}

#[test]
fn a_packet_of_the_old_wire_is_dropped() {
    let mut a = World::new(1, "old-a");
    let c = World::new(2, "old-c");
    a.open(&[(2, c.public.clone(), c.address.clone())]);
    let old = mesa_wire::encode(
        &mesa_wire::Packet {
            hop: 0,
            body: mesa_wire::Body::Peek(mesa_wire::Name {
                publisher: mesa_wire::PeerId(1),
                domain: mesa_wire::DomainTag::new(DOMAIN).unwrap(),
                rift: 0,
                bloq: 13,
                fragment: mesa_wire::Fragment::Init,
                path: b"publ/page",
            }),
        },
        mesa_wire::Limits::DATAGRAM,
    )
    .unwrap();
    let reply = call(
        "EngineStep",
        &mut [&mut a.engine, &mut a.endpoint],
        r([r([r([t("Receive"), n(2), n(1), b(&old)])])]),
    );
    let records = reply.at(0).unwrap().at(0).unwrap().at(1).unwrap();
    assert_eq!(
        records.at(0).unwrap().at(0).unwrap().str().unwrap(),
        "Dropped",
        "{records:?}"
    );
}

#[test]
fn a_restored_authority_keeps_what_it_refused() {
    let dir = folder("authority");
    let file = format!("{dir}/authority");
    let key = |seed: u8| {
        b(mesa_crypto::KeyPair::from_seed(&[seed; 32])
            .public_key()
            .as_bytes())
    };
    let (_, mut authority) = make("Authority", &mut [], r([n(11), n(0), n(0)]));
    let reply = call(
        "AuthorityStep",
        &mut [&mut authority],
        r([r([
            r([t("Register"), t(DOMAIN), n(0), n(1)]),
            r([t("Ready"), t(DOMAIN), n(1), n(1)]),
            r([t("Accept"), n(0), point(5, 2, 0, &key(1))]),
        ])]),
    );
    all_accepted(&reply);
    settle(&mut authority, &file, &reply);
    let held = call("AuthorityPeer", &mut [&mut authority], r([n(5)]));
    let revision = held.at(0).unwrap().clone();
    assert_eq!(held.at(2).unwrap().at(0).unwrap(), &n(1));
    // The operator blocks the peer; the block is durable too.
    let reply = call(
        "AuthorityStep",
        &mut [&mut authority],
        r([r([r([t("Block"), n(5), n(1)])])]),
    );
    all_accepted(&reply);
    settle(&mut authority, &file, &reply);
    drop(authority);

    // A new process: the checkpoint from the file, a new incarnation.
    let saved = std::fs::read(&file).unwrap();
    let (_, mut authority) = make("Authority", &mut [], r([n(12), b(&saved), n(0)]));
    let held = call("AuthorityPeer", &mut [&mut authority], r([n(5)]));
    // Not ordinary: blocked, and not vouched for again since the restart.
    assert_eq!(
        held.at(2).unwrap(),
        &r([n(0), n(1), n(0), n(1), n(0), n(1), n(0)])
    );
    let revision_now = held.at(0).unwrap().clone();
    assert_ne!(revision, revision_now);
    let refused = |authority: &mut Option<Object>, candidate: V| {
        let reply = call(
            "AuthorityStep",
            &mut [authority],
            r([r([
                r([t("Ready"), t(DOMAIN), n(1), n(1)]),
                r([t("Accept"), revision_now.clone(), candidate]),
            ])]),
        );
        reply.at(0).unwrap().at(1).unwrap().clone()
    };
    // An older life, and a different key at the same life, are refused.
    assert_eq!(
        refused(&mut authority, point(5, 1, 0, &key(1))),
        r([n(1), t("Rollback")])
    );
    assert_eq!(
        refused(&mut authority, point(5, 2, 0, &key(2))),
        r([n(1), t("Conflict")])
    );
    // The same point is not taken either while the block stands.
    assert_eq!(
        refused(&mut authority, point(5, 2, 0, &key(1))),
        r([n(1), t("Unavailable")])
    );
    let held = call("AuthorityPeer", &mut [&mut authority], r([n(5)]));
    assert_eq!(held.at(2).unwrap().at(0).unwrap(), &n(0));
    assert_eq!(held.at(2).unwrap().at(1).unwrap(), &n(1));
    // The block is lifted: the point is accepted, and the peer is ordinary.
    let reply = call(
        "AuthorityStep",
        &mut [&mut authority],
        r([r([r([t("Block"), n(5), n(0)])])]),
    );
    all_accepted(&reply);
    settle(&mut authority, &file, &reply);
    let now = call("AuthorityPeer", &mut [&mut authority], r([n(5)]));
    let reply = call(
        "AuthorityStep",
        &mut [&mut authority],
        r([r([
            r([t("Advance"), n(5000)]),
            r([
                t("Accept"),
                now.at(0).unwrap().clone(),
                point(5, 2, 0, &key(1)),
            ]),
        ])]),
    );
    all_accepted(&reply);
    settle(&mut authority, &file, &reply);
    let held = call("AuthorityPeer", &mut [&mut authority], r([n(5)]));
    assert_eq!(held.at(2).unwrap().at(0).unwrap(), &n(1));
    // A clock that goes back does not stop the caller from naming a key.
    let reply = call(
        "AuthorityStep",
        &mut [&mut authority],
        r([r([
            r([t("Advance"), n(10)]),
            r([
                t("Accept"),
                held.at(0).unwrap().clone(),
                point(5, 3, 0, &key(3)),
            ]),
        ])]),
    );
    all_accepted(&reply);
    let _ = std::fs::remove_dir_all(&dir);
}

/// A point the authority refuses when it accepts leaves no request behind:
/// the same point is refused again for the same reason, and not as busy.
#[test]
fn a_refused_point_leaves_no_request() {
    let dir = folder("refused");
    let file = format!("{dir}/authority");
    let key = |seed: u8| {
        b(mesa_crypto::KeyPair::from_seed(&[seed; 32])
            .public_key()
            .as_bytes())
    };
    // An authority with room for one peer.
    let limits = r([n(4), n(1), n(8), n(4096), n(1 << 20)]);
    let (_, mut authority) = make("Authority", &mut [], r([n(12), n(0), limits]));
    let reply = call(
        "AuthorityStep",
        &mut [&mut authority],
        r([r([
            r([t("Register"), t(DOMAIN), n(0), n(1)]),
            r([t("Ready"), t(DOMAIN), n(1), n(1)]),
            r([t("Accept"), n(0), point(5, 1, 0, &key(1))]),
        ])]),
    );
    all_accepted(&reply);
    settle(&mut authority, &file, &reply);
    let mut refuse = || {
        let reply = call(
            "AuthorityStep",
            &mut [&mut authority],
            r([r([r([t("Accept"), n(0), point(6, 1, 0, &key(2))])])]),
        );
        let row = reply.at(0).unwrap().at(0).unwrap().clone();
        assert_eq!(row.at(0).unwrap(), &n(1), "{row:?}");
        row.at(1).unwrap().str().unwrap().to_string()
    };
    let first = refuse();
    assert_ne!(first, "Busy");
    assert_eq!(refuse(), first);
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn a_restored_manifest_is_not_older_than_its_floor() {
    let mut w = World::new(3, "manifest");
    w.open(&[]);
    let saved = std::fs::read(format!("{}/manifest", w.dir)).unwrap();
    let restore = |floor: u128| {
        attempt(
            "Keys",
            &mut [],
            r([
                n(3),
                t(DOMAIN),
                n(999),
                n(7),
                n(1000),
                r([b(&saved), n(floor)]),
            ]),
        )
    };
    assert!(restore(1).is_ok());
    assert_eq!(restore(2).err().unwrap(), "Rollback");
    // The key file is kept: a second import of it gives the same key and
    // makes no new file.
    let (_, mut keys) = restore(1).map(|(v, mut o)| (v, o.pop())).unwrap();
    let again = call(
        "KeysImport",
        &mut [&mut keys],
        r([t(&format!("{}/ring", w.dir)), r([n(1), n(1), n(0), n(0)])]),
    );
    assert_eq!(again, r([w.public.clone(), n(0)]));
    // Without the file and without leave to make one, there is no key.
    assert!(
        attempt(
            "KeysImport",
            &mut [&mut keys],
            r([t(&format!("{}/absent", w.dir)), r([n(2), n(1), n(0), n(0)])]),
        )
        .is_err()
    );
}

#[test]
fn durable_write_replaces_a_file_whole_and_names_resolve() {
    let dir = folder("persist");
    let file = format!("{dir}/mark");
    call("Persist", &mut [], r([t(&file), b("one")]));
    // A write that stopped before its end left a part of a file. The file
    // from before is whole, and the next write does not use the part.
    std::fs::write(format!("{file}.partial"), b"sec").unwrap();
    assert_eq!(std::fs::read(&file).unwrap(), b"one");
    call("Persist", &mut [], r([t(&file), b("second")]));
    assert_eq!(std::fs::read(&file).unwrap(), b"second");
    assert_eq!(std::fs::read(format!("{file}.partial")).unwrap(), b"sec");
    // A link beside the file leads out of the folder. A write does not
    // follow it, and leaves no part of its own.
    let outside = folder("persist-outside");
    std::fs::write(format!("{outside}/kept"), b"kept").unwrap();
    std::fs::remove_file(format!("{file}.partial")).unwrap();
    std::os::unix::fs::symlink(format!("{outside}/kept"), format!("{file}.partial")).unwrap();
    call("Persist", &mut [], r([t(&file), b("third")]));
    assert_eq!(std::fs::read(&file).unwrap(), b"third");
    assert_eq!(std::fs::read(format!("{outside}/kept")).unwrap(), b"kept");
    let names = |dir: &str| {
        let mut names: Vec<_> = std::fs::read_dir(dir)
            .unwrap()
            .map(|e| e.unwrap().file_name().into_string().unwrap())
            .collect();
        names.sort();
        names
    };
    assert_eq!(names(&dir), ["mark", "mark.partial"]);
    // A new key file is for its owner only. A key the store refuses leaves
    // no file, and a key file that is there is never replaced.
    use std::os::unix::fs::PermissionsExt;
    let keys = || {
        make(
            "Keys",
            &mut [],
            r([n(9), t(DOMAIN), n(902), n(7), n(1000), n(0)]),
        )
        .1
    };
    let mut held = keys();
    let ring = format!("{dir}/ring");
    let import = |held: &mut Option<Object>, file: &str, version: u128| {
        attempt(
            "KeysImport",
            &mut [held],
            r([t(file), r([n(version), n(1), n(0), n(1)])]),
        )
    };
    let made = import(&mut held, &ring, 1).unwrap().0;
    assert_eq!(made.at(1).unwrap(), &n(1));
    let mode = std::fs::metadata(&ring).unwrap().permissions().mode();
    assert_eq!(mode & 0o777, 0o600);
    let seed = std::fs::read(&ring).unwrap();
    // The store has version 1 already, so it refuses a second key there.
    assert!(import(&mut held, &format!("{dir}/other"), 1).is_err());
    assert_eq!(names(&dir), ["mark", "mark.partial", "ring"]);
    let again = import(&mut keys(), &ring, 1).unwrap().0;
    assert_eq!(again, r([made.at(0).unwrap().clone(), n(0)]));
    assert_eq!(std::fs::read(&ring).unwrap(), seed);
    // A folder that is not there is an error, and not a file somewhere else.
    assert!(
        attempt(
            "Persist",
            &mut [],
            r([t(&format!("{dir}/absent/mark")), b("x")])
        )
        .is_err()
    );
    call("Remove", &mut [], r([t(&file), n(0)]));
    call("Remove", &mut [], r([t(&file), n(0)]));
    assert!(!std::path::Path::new(&file).exists());
    let found = call("Resolve", &mut [], r([t("localhost"), n(4000)]));
    assert!(found.list().unwrap().iter().any(|a| {
        let a: &Value = a;
        a.str().unwrap().ends_with(":4000")
    }));
    // A number that no endpoint has is told as such.
    assert_eq!(call("WaitReadable", &mut [], r([n(1_000_000), n(5)])), n(2));
    let _ = std::fs::remove_dir_all(&dir);
    let _ = std::fs::remove_dir_all(&outside);
}

/// An actor waits on an endpoint's number. When the endpoint closes, the
/// wait ends at once and says so, and the number is never an endpoint again.
#[test]
fn a_wait_ends_when_its_endpoint_closes() {
    let (_, mut endpoint) = make("Endpoint", &mut [], r([t("127.0.0.1:0"), n(1472), n(8)]));
    let number = call("EndpointSocket", &mut [&mut endpoint], r([]))
        .at(1)
        .unwrap()
        .clone();
    assert_eq!(
        call("WaitReadable", &mut [], r([number.clone(), n(5)])),
        n(0)
    );
    let waited = number.clone();
    let began = std::time::Instant::now();
    let wait = std::thread::spawn(move || call("WaitReadable", &mut [], r([waited, n(30_000)])));
    std::thread::sleep(std::time::Duration::from_millis(100));
    drop(endpoint);
    assert_eq!(wait.join().unwrap(), n(2));
    assert!(began.elapsed() < std::time::Duration::from_secs(10));
    let (_, mut next) = make("Endpoint", &mut [], r([t("127.0.0.1:0"), n(1472), n(8)]));
    let other = call("EndpointSocket", &mut [&mut next], r([]));
    assert_ne!(other.at(1).unwrap(), &number);
    assert_eq!(call("WaitReadable", &mut [], r([number, n(5)])), n(2));
}

/// A publisher changes its key. The reader is told the new key, and the
/// names of the publisher go on: a read in progress stops, and the next read
/// of the same peer gives its page.
#[test]
fn a_peer_changes_its_key_and_its_names_go_on() {
    let mut a = World::new(1, "turn-a");
    let mut c = World::new(2, "turn-b");
    let (a_peer, c_peer) = (
        (1, a.public.clone(), a.address.clone()),
        (2, c.public.clone(), c.address.clone()),
    );
    a.open(&[c_peer]);
    c.open(&[a_peer]);
    let k1 = c.public.clone();
    c.step(vec![r([t("Bind"), b("publ/one"), b("first"), r([])])]);
    a.step(vec![r([t("Read"), n(1), n(2), b("publ/one")])]);
    assert_eq!(exchange(&mut a, &mut c, 1), vec![(1, 0, b"first".to_vec())]);

    // The publisher gets a second key at life 2 and activates it. The old
    // key is then retired, and its version is deleted from the store.
    let imported = call(
        "KeysImport",
        &mut [&mut c.keys],
        r([t(&format!("{}/ring.2", c.dir)), r([n(2), n(2), n(0), n(1)])]),
    );
    let k2 = imported.at(0).unwrap().clone();
    assert_ne!(k1, k2);
    let accept = |world: &mut World, peer: u128, key: &V| {
        let held = call("AuthorityPeer", &mut [&mut world.authority], r([n(peer)]));
        let reply = call(
            "AuthorityStep",
            &mut [&mut world.authority],
            r([r([
                r([t("Advance"), n(2000)]),
                r([
                    t("Accept"),
                    held.at(0).unwrap().clone(),
                    point(peer, 2, 0, key),
                ]),
            ])]),
        );
        all_accepted(&reply);
        settle(
            &mut world.authority,
            &format!("{}/authority", world.dir),
            &reply,
        );
    };
    accept(&mut c, 2, &k2);
    let commit = |world: &mut World, offer: &V| {
        call(
            "Persist",
            &mut [],
            r([
                t(&format!("{}/manifest", world.dir)),
                offer.at(2).unwrap().clone(),
            ]),
        );
        let token = offer.at(0).unwrap();
        call(
            "KeysStep",
            &mut [&mut world.keys, &mut world.authority],
            r([
                t("Commit"),
                token.at(0).unwrap().clone(),
                token.at(1).unwrap().clone(),
            ]),
        );
    };
    let offer = call(
        "KeysStep",
        &mut [&mut c.keys, &mut c.authority],
        r([t("Prepare"), n(2)]),
    );
    commit(&mut c, &offer);
    let synced = call(
        "KeysSync",
        &mut [&mut c.keys, &mut c.authority, &mut c.engine],
        r([]),
    );
    assert_eq!(synced.at(0).unwrap().at(0).unwrap(), &n(0), "{synced:?}");
    let offer = call(
        "KeysStep",
        &mut [&mut c.keys, &mut c.authority],
        r([t("Retire"), n(1)]),
    );
    commit(&mut c, &offer);
    call(
        "KeysStep",
        &mut [&mut c.keys, &mut c.authority],
        r([t("Delete"), n(1)]),
    );
    // A retirement closes the engine (libmesa stops all work for a change of
    // the manifest). The key is activated again, and the engine is open.
    let closed = call(
        "KeysStep",
        &mut [&mut c.keys, &mut c.authority],
        r([t("Snapshot")]),
    );
    assert_eq!(closed.at(0).unwrap(), &n(0));
    let offer = call(
        "KeysStep",
        &mut [&mut c.keys, &mut c.authority],
        r([t("Prepare"), n(2)]),
    );
    commit(&mut c, &offer);
    let synced = call(
        "KeysSync",
        &mut [&mut c.keys, &mut c.authority, &mut c.engine],
        r([]),
    );
    assert_eq!(synced.at(0).unwrap().at(0).unwrap(), &n(0), "{synced:?}");
    let state = call(
        "KeysStep",
        &mut [&mut c.keys, &mut c.authority],
        r([t("Snapshot")]),
    );
    assert_eq!(state.at(0).unwrap(), &n(3));
    assert_eq!(state.at(2).unwrap(), &n(2));

    // The reader still holds the old key: a page under the new key does not
    // come to it. Then the reader is told the new key, and the read that is
    // in progress stops.
    c.step(vec![r([t("Bind"), b("publ/two"), b("second"), r([])])]);
    a.step(vec![r([t("Read"), n(2), n(2), b("publ/two")])]);
    for now in 10..40 {
        c.pump(now);
        assert!(a.pump(now).is_empty());
        std::thread::sleep(std::time::Duration::from_millis(2));
    }
    accept(&mut a, 2, &k2);
    let synced = call(
        "AuthoritySync",
        &mut [&mut a.authority, &mut a.engine, &mut a.endpoint],
        r([r([n(2)])]),
    );
    let stopped = synced.at(0).unwrap().at(0).unwrap().at(1).unwrap();
    assert!(
        stopped.list().unwrap().iter().any(|record| {
            record.at(0).unwrap().str().unwrap() == "ReadFinished"
                && record.at(1).unwrap() == &n(2)
                && record.at(2).unwrap() == &n(1)
        }),
        "{stopped:?}"
    );
    // A lower life is refused from now on: the old key does not come back.
    let held = call("AuthorityPeer", &mut [&mut a.authority], r([n(2)]));
    let back = call(
        "AuthorityStep",
        &mut [&mut a.authority],
        r([r([r([
            t("Accept"),
            held.at(0).unwrap().clone(),
            point(2, 1, 0, &k1),
        ])])]),
    );
    assert_eq!(
        back.at(0).unwrap().at(0).unwrap(),
        &r([n(1), t("Rollback")])
    );

    // The same name of the same peer is read again, under the new key.
    a.step(vec![r([t("Read"), n(3), n(2), b("publ/two")])]);
    assert_eq!(
        exchange(&mut a, &mut c, 1000),
        vec![(3, 0, b"second".to_vec())]
    );
}

/// A file that does not hold what Mesa wrote is refused. Nothing is made
/// from it, and nothing starts as if the file were not there.
#[test]
fn files_that_are_not_whole_are_refused() {
    let mut w = World::new(4, "spoiled");
    w.open(&[]);
    let manifest = std::fs::read(format!("{}/manifest", w.dir)).unwrap();
    let authority = std::fs::read(format!("{}/authority", w.dir)).unwrap();
    let keys = |bytes: &[u8]| {
        attempt(
            "Keys",
            &mut [],
            r([n(4), t(DOMAIN), n(77), n(7), n(1000), r([b(bytes), n(0)])]),
        )
        .map(|_| ())
    };
    let trusted =
        |bytes: &[u8]| attempt("Authority", &mut [], r([n(78), b(bytes), n(0)])).map(|_| ());
    assert!(keys(&manifest).is_ok());
    assert!(trusted(&authority).is_ok());
    // Cut short, changed, empty, or the file of the other kind.
    assert!(keys(&manifest[..manifest.len() / 2]).is_err());
    assert!(trusted(&authority[..authority.len() / 2]).is_err());
    assert!(keys(b"").is_err());
    assert!(trusted(b"").is_err());
    assert!(keys(&authority).is_err());
    assert!(trusted(&manifest).is_err());
    let mut bent = manifest.clone();
    let at = bent.iter().position(|c| *c == b'4').unwrap();
    bent[at] = b'5';
    assert!(keys(&bent).is_err());
    // The manifest of another world, and of another host epoch.
    assert_eq!(
        attempt(
            "Keys",
            &mut [],
            r([
                n(5),
                t(DOMAIN),
                n(77),
                n(7),
                n(1000),
                r([b(&manifest), n(0)])
            ]),
        )
        .err()
        .unwrap(),
        "Rollback"
    );
    assert_eq!(
        attempt(
            "Keys",
            &mut [],
            r([
                n(4),
                t(DOMAIN),
                n(77),
                n(8),
                n(1000),
                r([b(&manifest), n(0)])
            ]),
        )
        .err()
        .unwrap(),
        "Rollback"
    );
    // A key file that is not 32 bytes is not a key, and is not replaced.
    let ring = format!("{}/ring", w.dir);
    std::fs::write(&ring, b"short").unwrap();
    let (_, mut again) = make(
        "Keys",
        &mut [],
        r([
            n(4),
            t(DOMAIN),
            n(79),
            n(7),
            n(1000),
            r([b(&manifest), n(0)]),
        ]),
    );
    assert!(
        attempt(
            "KeysImport",
            &mut [&mut again],
            r([t(&ring), r([n(1), n(1), n(0), n(1)])]),
        )
        .is_err()
    );
    assert_eq!(std::fs::read(&ring).unwrap(), b"short");
}

#[test]
fn a_name_comes_from_the_first_key_and_stays_when_the_key_changes() {
    let key = |seed: u8| {
        b(mesa_crypto::KeyPair::from_seed(&[seed; 32])
            .public_key()
            .as_bytes())
    };
    let made = |first: u8, live: u8, domain: &str| {
        call("NamePass", &mut [], r([key(first), key(live), t(domain)]))
    };
    let one = made(1, 1, DOMAIN);
    let name = one.at(1).unwrap().n().unwrap();
    // The name is wider than 64 bits: Mesa takes no shorter name for a
    // world that proves itself.
    assert!(name > u64::MAX as u128);
    assert_eq!(made(1, 1, DOMAIN), one);
    // A later key gives another pass and the same name.
    let later = made(1, 2, DOMAIN);
    assert_ne!(later.at(0).unwrap(), one.at(0).unwrap());
    assert_eq!(later.at(1).unwrap(), one.at(1).unwrap());
    // Another first key, or another domain, is another name.
    assert_ne!(made(2, 2, DOMAIN).at(1).unwrap(), one.at(1).unwrap());
    assert_ne!(made(1, 1, "elsewhere").at(1).unwrap(), one.at(1).unwrap());
    // libmesa reads the pass as a pass of that name.
    let bytes = one.at(0).unwrap().bar().unwrap().to_vec();
    let parsed = mesa_identity::suite_c::parse_pass(
        &bytes,
        mesa_wire::DomainTag::new(DOMAIN).unwrap(),
        Default::default(),
    )
    .unwrap();
    let bound = mesa_identity::suite_c::crypto::BoundPass::new(parsed).unwrap();
    assert_eq!(bound.name().0, name);
    assert!(bound.unverified().claims().evidence().is_empty());
    let prefix = call("Prefix", &mut [], r([n(name)]));
    let text = std::str::from_utf8(prefix.bar().unwrap())
        .unwrap()
        .to_string();
    assert!(text.starts_with("/~") && text.ends_with("//1/"), "{text}");
}

/// World I has a card for world R. R has no card for I and does not know its
/// address. I pokes R. R asks the address the poke came from for a proof, I
/// serves it, and R screens it: the knock. Nothing of I reaches R's engine
/// before R accepts I.
#[test]
fn a_stranger_knocks_and_is_heard_once_it_proves_its_name() {
    let mut i = World::minted("knock-i", 41);
    let mut rx = World::minted("knock-r", 42);
    assert!(i.id > u64::MAX as u128 && rx.id > u64::MAX as u128);
    let peer = |w: &World| (w.id, w.public.clone(), w.address.clone());
    let (pi, pr) = (peer(&i), peer(&rx));
    i.open(&[pr]);
    rx.open(&[]);
    call(
        "EndpointContact",
        &mut [&mut rx.endpoint],
        r([n(rx.id), n(1), t(DOMAIN), n(77), n(60_000)]),
    );
    let tick = |w: &mut World, now: u128| {
        call(
            "EndpointStep",
            &mut [&mut w.endpoint],
            r([r([r([t("Advance"), n(now)])])]),
        );
    };
    // I's proof for R: its pass, said to R at R's life, under the path every
    // world of this profile asks for.
    let pass = call(
        "NamePass",
        &mut [],
        r([i.public.clone(), i.public.clone(), t(DOMAIN)]),
    );
    let at = call("ProofPath", &mut [], r([n(rx.id), n(1)]));
    let page = call(
        "ProofPage",
        &mut [],
        r([pass.at(0).unwrap().clone(), n(i.id), n(1), n(rx.id), n(1)]),
    );
    i.step(vec![r([t("Bind"), at, page, r([])])]);
    // The poke: a small page for R under a carrier path, and one name.
    let carrier = call(
        "EngineSpace",
        &mut [&mut i.engine],
        r([t("CarrierPath"), n(rx.id), b("hint"), n(1)]),
    );
    assert!(carrier.bar().unwrap().starts_with(b"chum/"));
    i.step(vec![r([t("Bind"), carrier.clone(), b([1]), r([n(rx.id)])])]);
    i.step(vec![r([t("Poke"), n(rx.id), carrier.clone(), b("held/0")])]);
    let heard = |w: &mut World| {
        let got = call(
            "EndpointStep",
            &mut [&mut w.endpoint],
            r([r([r([t("Receive"), n(8)])])]),
        );
        let got = got.at(0).unwrap();
        // A stranger's packet is not given to the caller as a packet.
        assert_eq!(got.at(1).unwrap(), &r([]), "{got:?}");
        (
            got.at(4).unwrap().list().unwrap().to_vec(),
            got.at(2).unwrap().n().unwrap(),
        )
    };
    let knocks = |w: &mut World| heard(w).0;
    assert_eq!(
        call("WaitReadable", &mut [], r([rx.fd.clone(), n(2000)])),
        n(1)
    );
    // Before R's endpoint has the time, it has no deadline to give: the
    // poke is dropped and counted.
    assert_eq!(heard(&mut rx), (vec![], 1));
    tick(&mut rx, 1_700_000_000_000);
    i.step(vec![r([t("Poke"), n(rx.id), carrier.clone(), b("held/1")])]);
    assert_eq!(
        call("WaitReadable", &mut [], r([rx.fd.clone(), n(2000)])),
        n(1)
    );
    // The poke arrives. R asks for the proof and has no knock yet.
    assert_eq!(heard(&mut rx), (vec![], 0));
    assert_eq!(
        call("WaitReadable", &mut [], r([i.fd.clone(), n(2000)])),
        n(1)
    );
    // R is a peer of I, so I's engine takes the ask and serves the proof.
    i.pump(1);
    assert_eq!(
        call("WaitReadable", &mut [], r([rx.fd.clone(), n(2000)])),
        n(1)
    );
    let found = knocks(&mut rx);
    assert_eq!(found.len(), 1, "{found:?}");
    let knock = &found[0];
    assert_eq!(knock.at(0).unwrap(), &n(i.id));
    assert_eq!(knock.at(1).unwrap(), &n(1));
    assert_eq!(knock.at(2).unwrap(), &i.public);
    assert_eq!(knock.at(3).unwrap(), pass.at(0).unwrap());
    let host = knock.at(4).unwrap().str().unwrap();
    let port = knock.at(5).unwrap().n().unwrap();
    assert_eq!(&t(&format!("{host}:{port}")), &i.address);
    // The knock freed the stranger's place: the time passes, it pokes
    // again, and it is asked and heard again.
    tick(&mut rx, 1_700_000_001_000);
    i.step(vec![r([t("Poke"), n(rx.id), carrier, b("held/2")])]);
    assert_eq!(
        call("WaitReadable", &mut [], r([rx.fd.clone(), n(2000)])),
        n(1)
    );
    assert!(knocks(&mut rx).is_empty());
    assert_eq!(
        call("WaitReadable", &mut [], r([i.fd.clone(), n(2000)])),
        n(1)
    );
    i.pump(2);
    assert_eq!(
        call("WaitReadable", &mut [], r([rx.fd.clone(), n(2000)])),
        n(1)
    );
    assert_eq!(knocks(&mut rx), found);
    // R accepts I with what the knock said, and the two exchange a page.
    rx.admit(&[pi]);
    i.step(vec![r([t("Bind"), b("publ/hello"), b("heard"), r([])])]);
    rx.step(vec![r([t("Read"), n(5), n(i.id), b("publ/hello")])]);
    assert_eq!(
        exchange(&mut rx, &mut i, 2),
        vec![(5, 0, b"heard".to_vec())]
    );
}

/// A world that says a name its key does not give gets no knock.
#[test]
fn a_stranger_whose_key_does_not_give_its_name_is_not_heard() {
    let mut x = World::new((1u128 << 100) + 7, "liar-x");
    let mut rx = World::minted("liar-r", 43);
    x.open(&[(rx.id, rx.public.clone(), rx.address.clone())]);
    rx.open(&[]);
    call(
        "EndpointContact",
        &mut [&mut rx.endpoint],
        r([n(rx.id), n(1), t(DOMAIN), n(78), n(60_000)]),
    );
    call(
        "EndpointStep",
        &mut [&mut rx.endpoint],
        r([r([r([t("Advance"), n(1_700_000_000_000)])])]),
    );
    let pass = call(
        "NamePass",
        &mut [],
        r([x.public.clone(), x.public.clone(), t(DOMAIN)]),
    );
    assert_ne!(pass.at(1).unwrap(), &n(x.id));
    let at = call("ProofPath", &mut [], r([n(rx.id), n(1)]));
    let page = call(
        "ProofPage",
        &mut [],
        r([pass.at(0).unwrap().clone(), n(x.id), n(1), n(rx.id), n(1)]),
    );
    x.step(vec![r([t("Bind"), at, page, r([])])]);
    let carrier = call(
        "EngineSpace",
        &mut [&mut x.engine],
        r([t("CarrierPath"), n(rx.id), b("hint"), n(1)]),
    );
    x.step(vec![r([t("Bind"), carrier.clone(), b([1]), r([n(rx.id)])])]);
    x.step(vec![r([t("Poke"), n(rx.id), carrier, b("held/0")])]);
    let mut heard = 0;
    for round in 1..40u128 {
        x.pump(round);
        let got = call(
            "EndpointStep",
            &mut [&mut rx.endpoint],
            r([r([r([t("Receive"), n(8)])])]),
        );
        heard += got.at(0).unwrap().at(4).unwrap().list().unwrap().len();
        std::thread::sleep(std::time::Duration::from_millis(5));
    }
    assert_eq!(heard, 0);
}
