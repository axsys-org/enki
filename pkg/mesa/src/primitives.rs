//! Reading the names in a packet, for a caller that looks before its engine.
use crate::{
    object::*,
    value::{Result, Value as V, err},
};
use mesa_wire as wire;

pub fn wire_limits(d: &V) -> Result<wire::Limits> {
    if d.list()?.is_empty() {
        Ok(wire::Limits::DATAGRAM)
    } else {
        Ok(wire::Limits {
            max_packet: d.at(0)?.size()?,
            max_path: d.at(1)?.size()?,
            max_fragment: d.at(2)?.size()?,
        })
    }
}
fn name(n: wire::Name<'_>) -> V {
    V::row([
        V::num(n.publisher.0),
        V::num(n.rift as u128),
        V::bytes(n.path),
    ])
}

pub fn dispatch(op: &str, _: &mut Handles, d: &V) -> Result<Output> {
    Ok(match op {
        // The names a Mesa-v1 packet carries, or 0 when the bytes are not
        // one. Nothing is checked here: the engine authenticates a page, and
        // a name read this way is only a hint of what to ask for.
        "PacketNames" => {
            let domain = wire::DomainTag::new(d.at(2)?.str()?).map_err(err)?;
            data(
                match wire::profile::Profile::MesaV1.decode(
                    d.at(0)?.bar()?,
                    wire_limits(d.at(1)?)?,
                    domain,
                ) {
                    Err(_) => V::num(0),
                    Ok(p) => match p.body {
                        wire::Body::Peek(n) => V::row([V::num(0), name(n)]),
                        wire::Body::Page { name: n, .. } => V::row([V::num(1), name(n)]),
                        wire::Body::Poke { ack, payload, .. } => {
                            V::row([V::num(2), name(ack), name(payload)])
                        }
                    },
                },
            )
        }
        _ => return Err("unknown primitive".into()),
    })
}
