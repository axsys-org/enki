use crate::value::{Result, Value};
use mesa_core::{Engine, protection::SignedPublic};
use std::net::UdpSocket;

/// One UDP socket for all peers. `socket` is a second handle on the same
/// socket: its descriptor is what a waiting actor polls. Both close together.
pub struct Endpoint {
    pub endpoint: mesa_transport::UdpEndpoint,
    pub socket: UdpSocket,
    /// First contact. A packet from an address that is not a route stops
    /// here. `hints` are the addresses the contact driver is talking to.
    pub contact: Option<mesa_urbit::contact::Contact>,
    pub hints: std::collections::BTreeMap<u64, std::net::SocketAddr>,
    pub next: u64,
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
    pub fn kind(&self) -> &'static str {
        match self {
            Self::Config(_) => "Config",
            Self::Engine(_) => "Engine",
            Self::Endpoint(_) => "Endpoint",
            Self::Authority(_) => "Authority",
            Self::Keys(_) => "Keys",
        }
    }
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
