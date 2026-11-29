//! A world's name from its first key (suite C), and the forms of the Mesa
//! profile that peers of that kind share: the prefix a signature is bound to.
use crate::{
    object::*,
    value::{Result, Value as V, err},
};
use mesa_identity::suite_c::{self, crypto::BoundPass};
use mesa_noun::{atom::Atom, mat};

/// A pass with no evidence: 'c', the first key, the live key, and the domain.
/// libmesa reads a pass and has no maker of one, so the layout is written here
/// and read back through libmesa before it is given out.
fn pass(genesis: &[u8; 32], live: &[u8; 32], domain: &str) -> Result<Vec<u8>> {
    let inner = mat::mat(&Atom::from_le_bytes(domain.as_bytes().to_vec()), 63 * 8).map_err(err)?;
    let dat = Atom::from_le_bytes(inner.bytes);
    let outer = mat::mat(&dat, 4096).map_err(err)?;
    let mut out = Vec::with_capacity(65 + outer.bytes.len());
    out.push(b'c');
    out.extend_from_slice(genesis);
    out.extend_from_slice(live);
    out.extend_from_slice(&outer.bytes);
    Ok(out)
}

pub fn dispatch(op: &str, _: &mut Handles, d: &V) -> Result<Output> {
    Ok(match op {
        // The pass of a world, and the name that pass gives. The name comes
        // from the first key and the domain; a later key changes the pass
        // and not the name.
        "NamePass" => {
            let domain = d.at(2)?.str()?;
            let bytes = pass(&d.at(0)?.fixed()?, &d.at(1)?.fixed()?, domain)?;
            let tag = mesa_wire::DomainTag::new(domain).map_err(err)?;
            let parsed =
                suite_c::parse_pass(&bytes, tag, suite_c::Limits::default()).map_err(err)?;
            let name = BoundPass::new(parsed).map_err(err)?.name().0;
            data(V::row([V::bytes(&bytes), V::num(name)]))
        }
        // What Mesa binds each signature of a world to, in the form that
        // every Mesa-v1 peer of this profile uses.
        "Prefix" => data(V::bytes(
            mesa_urbit::path::beam_prefix(d.at(0)?.n()?, 0).map_err(err)?,
        )),
        _ => return Err("unknown identity operation".into()),
    })
}
