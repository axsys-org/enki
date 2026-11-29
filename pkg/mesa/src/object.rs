use crate::value::{Result, Value};
use mesa_core::{Engine, protection::SignedPublic};
use std::{
    collections::BTreeMap,
    io::Write,
    net::UdpSocket,
    os::unix::net::UnixStream,
    sync::{
        Arc, Mutex,
        atomic::{AtomicU64, Ordering},
    },
};

/// What an actor that waits for packets has of an endpoint: a number. Under
/// that number the bridge holds a second handle on the socket, and a pair of
/// connected sockets that wakes a wait when the endpoint closes. A number is
/// given once and never again, so a wait on a closed endpoint ends, and it
/// cannot become a wait on something else.
pub struct Waiter {
    pub socket: UdpSocket,
    pub closed: UnixStream,
    close: UnixStream,
}
static WAITERS: Mutex<BTreeMap<u64, Arc<Waiter>>> = Mutex::new(BTreeMap::new());
static NEXT_WAITER: AtomicU64 = AtomicU64::new(1);
fn waiters() -> std::sync::MutexGuard<'static, BTreeMap<u64, Arc<Waiter>>> {
    WAITERS.lock().unwrap_or_else(|e| e.into_inner())
}
pub fn waiter_open(socket: UdpSocket) -> std::io::Result<u64> {
    let (close, closed) = UnixStream::pair()?;
    let number = NEXT_WAITER.fetch_add(1, Ordering::Relaxed);
    waiters().insert(
        number,
        Arc::new(Waiter {
            socket,
            closed,
            close,
        }),
    );
    Ok(number)
}
/// The waiter of a number, while its endpoint is open. A wait holds it for
/// as long as it polls, so the descriptors it polls stay open.
pub fn waiter(number: u64) -> Option<Arc<Waiter>> {
    waiters().get(&number).cloned()
}

/// One UDP socket for all peers. `waiter` is the number of a second handle
/// on the same socket, for the actor that waits for packets.
pub struct Endpoint {
    pub endpoint: mesa_transport::UdpEndpoint,
    pub waiter: u64,
    /// First contact. A packet from an address that is not a route stops
    /// here. `hints` are the addresses the contact driver is talking to.
    pub contact: Option<mesa_urbit::contact::Contact>,
    pub hints: BTreeMap<u64, std::net::SocketAddr>,
    pub next: u64,
    /// The contact driver has the time. Before that it has no deadline to
    /// give a stranger, so a stranger is not heard.
    pub ticked: bool,
}
impl Drop for Endpoint {
    fn drop(&mut self) {
        if let Some(w) = waiters().remove(&self.waiter) {
            let _ = (&w.close).write(&[1]);
        }
    }
}
/// Key custody: the key objects in memory and the manifest state machine.
/// A seed enters through `KeysImport` from a file and never leaves the bridge.
pub struct Keys {
    pub store: mesa_keys::SoftwareStore,
    pub activation: mesa_keys::Activation,
}
pub enum Object {
    Config(mesa_core::Config),
    Engine(Engine<SignedPublic>),
    Endpoint(Endpoint),
    Authority(mesa_jael::Jael),
    Keys(Keys),
}
impl Object {
    pub fn charge(&self) -> usize {
        std::mem::size_of_val(self)
            + match self {
                Self::Engine(e) => core_charge(e.usage()),
                Self::Endpoint(e) => 65536 + e.endpoint.routes().len() * 64,
                // The authority and the manifest are bounded by their limits; the
                // pending proposal is the larger part.
                Self::Authority(j) => {
                    let a = j.authority();
                    a.pending().map_or(0, |p| p.checkpoint.len())
                        + a.snapshot().peers.len() * 512
                        + j.pending_bytes()
                }
                Self::Keys(k) => 4096 + k.activation.pending().map_or(0, |p| p.checkpoint.len()),
                _ => 1024,
            }
    }
}
pub type Handles = Vec<Option<Object>>;
pub fn get(h: &mut Handles, i: usize) -> Result<&mut Object> {
    h.get_mut(i)
        .and_then(Option::as_mut)
        .ok_or_else(|| "closed or moved handle".into())
}
pub fn take(h: &mut Handles, i: usize) -> Result<Object> {
    h.get_mut(i)
        .and_then(Option::take)
        .ok_or_else(|| "closed or moved handle".into())
}
pub fn output(o: Object) -> (Value, Vec<Object>) {
    (Value::num(0), vec![o])
}
pub fn data(v: Value) -> (Value, Vec<Object>) {
    (v, vec![])
}
pub type Output = (Value, Vec<Object>);
#[macro_export]
macro_rules! obj {
    ($h:expr,$i:expr,$v:ident) => {
        match $crate::object::get($h, $i)? {
            $crate::object::Object::$v(x) => x,
            _ => return Err(concat!("expected ", stringify!($v)).into()),
        }
    };
}

fn core_charge(u: mesa_core::Usage) -> usize {
    u.binding_bytes
        + u.binding_proof_bytes
        + u.reassembly_bytes
        + u.unverified_bytes
        + 256
            * (u.peers
                + u.namespace_slots
                + u.bindings
                + u.reads
                + u.pending_interests
                + u.received_fragments
                + u.unverified_fragments)
}
