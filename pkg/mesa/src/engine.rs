//! An engine's bounds, its events as the caller spells them, and its actions.
use crate::{
    obj,
    object::*,
    value::{Result, Value as V, err, nums},
};
use mesa_core::{self as core, Action as A, Attachment, Event as E, PeerId};
pub fn config(d: &V) -> Result<core::Config> {
    let mut c = core::Config::default();
    if !d.list()?.is_empty() {
        c.wire = crate::primitives::wire_limits(d.at(0)?)?;
        c.bloq = d.at(1)?.u()?.try_into().map_err(err)?;
        c.max_peers = d.at(2)?.size()?;
        c.max_bindings = d.at(3)?.size()?;
        c.max_binding_bytes = d.at(4)?.size()?;
        c.max_read_bytes = d.at(5)?.size()?;
        c.max_reassembly_bytes = d.at(6)?.size()?;
        c.max_unverified_bytes = d.at(7)?.size()?;
        c.max_reads = d.at(8)?.size()?;
        c.max_fragments = d.at(9)?.size()?;
        c.window = d.at(10)?.size()?;
        c.retry_after = d.at(11)?.u()?;
        c.read_timeout = d.at(12)?.u()?;
        c.max_attempts = d.at(13)?.u()?.try_into().map_err(err)?;
    }
    if c.wire.max_packet > 65535
        || c.wire.max_fragment > 65535
        || c.max_peers > 4096
        || c.max_bindings > 65536
        || c.max_binding_bytes > 64 << 20
        || c.max_read_bytes > 8 << 20
        || c.max_reassembly_bytes > 64 << 20
        || c.max_unverified_bytes > 8 << 20
        || c.max_reads > 4096
        || c.max_fragments > 65536
    {
        return Err("bridge engine limit".into());
    }
    Ok(c)
}
pub fn config_value(c: &core::Config) -> V {
    V::row([
        nums([
            c.wire.max_packet as u128,
            c.wire.max_path as u128,
            c.wire.max_fragment as u128,
        ]),
        V::num(c.bloq as u128),
        V::num(c.max_peers as u128),
        V::num(c.max_bindings as u128),
        V::num(c.max_binding_bytes as u128),
        V::num(c.max_read_bytes as u128),
        V::num(c.max_reassembly_bytes as u128),
        V::num(c.max_unverified_bytes as u128),
        V::num(c.max_reads as u128),
        V::num(c.max_fragments as u128),
        V::num(c.window as u128),
        V::num(c.retry_after as u128),
        V::num(c.read_timeout as u128),
        V::num(c.max_attempts as u128),
    ])
}
pub fn action(a: A) -> V {
    match a {
        A::Send {
            peer,
            attachment,
            bytes,
        } => V::row([
            V::text("Send"),
            V::num(peer.0),
            V::num(attachment.0 as u128),
            V::bytes(bytes),
        ]),
        A::ReadFinished { id, result } => match result {
            Ok(b) => V::row([
                V::text("ReadFinished"),
                V::num(id as u128),
                V::num(0),
                V::bytes(b),
            ]),
            Err(e) => V::row([
                V::text("ReadFinished"),
                V::num(id as u128),
                V::num(1),
                V::text(err(e)),
            ]),
        },
        A::Dropped(e) => V::row([V::text("Dropped"), V::text(err(e))]),
        A::SetTimer(t) => V::row([
            V::text("SetTimer"),
            t.map_or(V::num(0), |t| nums([t as u128])),
        ]),
    }
}
/// One event of `EngineStep`: its tag and the data after the tag.
pub fn event<'a>(tag: &str, d: &'a V) -> Result<E<'a>> {
    Ok(match tag {
        "SetService" => E::SetService {
            peer: PeerId(d.at(0)?.n()?),
            allowed: d.at(1)?.bool()?,
        },
        "ReplaceAttachment" => E::ReplaceAttachment(core::host::AttachmentUpdate {
            peer: PeerId(d.at(0)?.n()?),
            expected_generation: d.at(1)?.u()?,
            generation: d.at(2)?.u()?,
            attached: d.at(3)?.bool()?,
        }),
        "Bind" => E::Bind {
            path: d.at(0)?.bar()?.to_vec(),
            bytes: d.at(1)?.bar()?.to_vec(),
            access: if d.at(2)?.list()?.is_empty() {
                core::Access::Public
            } else {
                core::Access::Peer(PeerId(d.at(2)?.at(0)?.n()?))
            },
        },
        "Unbind" => E::Unbind {
            path: d.at(0)?.bar()?,
        },
        "RetireBefore" => E::RetireBefore {
            prefix: d.at(0)?.bar()?.to_vec(),
            suffix: d.at(1)?.bar()?.to_vec(),
        },
        "Read" => E::Read {
            id: d.at(0)?.u()?,
            peer: PeerId(d.at(1)?.n()?),
            path: d.at(2)?.bar()?.to_vec(),
        },
        "ReadPrivate" => E::ReadPrivate {
            id: d.at(0)?.u()?,
            peer: PeerId(d.at(1)?.n()?),
            path: d.at(2)?.bar()?.to_vec(),
        },
        "Poke" => E::Poke {
            peer: PeerId(d.at(0)?.n()?),
            path: d.at(1)?.bar()?.to_vec(),
            ack: d.at(2)?.bar()?.to_vec(),
        },
        "Cancel" => E::Cancel { id: d.at(0)?.u()? },
        "AdvanceTo" => E::AdvanceTo(d.at(0)?.u()?),
        "Receive" => E::Receive {
            claimed_peer: PeerId(d.at(0)?.n()?),
            attachment: Attachment(d.at(1)?.u()?),
            bytes: d.at(2)?.bar()?,
        },
        _ => return Err(format!("unknown engine event {tag}")),
    })
}
pub fn dispatch(op: &str, h: &mut Handles, d: &V) -> Result<Output> {
    Ok(match op {
        "Config" => output(Object::Config(config(d)?)),
        "ConfigFields" => data(config_value(obj!(h, 0, Config))),
        _ => return Err("unknown engine operation".into()),
    })
}
