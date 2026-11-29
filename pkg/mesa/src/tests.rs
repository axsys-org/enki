use super::*;
fn n(x: u128) -> V {
    V::num(x)
}
fn b(x: impl AsRef<[u8]>) -> V {
    V::bytes(x)
}
fn r(x: impl IntoIterator<Item = V>) -> V {
    V::row(x)
}
#[test]
fn lossless_values_and_bounds() {
    let v = r([n(u128::MAX), b([0, 1, 0, 255, 0]), r([n(0), r([])])]);
    assert_eq!(V::parse(&v.encode().unwrap()).unwrap(), v);
    assert!(V::parse(&[0, 2, 0, 0, 0, 1, 0]).is_err());
    assert!(V::parse(&[1, 255, 255, 255, 255]).is_err());
}
#[test]
fn ffi_rejects_duplicate_handles_and_closed_aliases() {
    unsafe {
        let input = r([]).encode().unwrap();
        let op = std::ffi::CString::new("MesaConfig").unwrap();
        let reply = em_call(
            op.as_ptr(),
            std::ptr::null(),
            0,
            input.as_ptr(),
            input.len(),
        );
        assert_eq!(em_reply_status(reply), 0);
        let handle = em_reply_take(reply, 0);
        em_reply_free(reply);
        let op = std::ffi::CString::new("MesaConfigFields").unwrap();
        let duplicates = [handle, handle];
        let reply = em_call(
            op.as_ptr(),
            duplicates.as_ptr(),
            2,
            input.as_ptr(),
            input.len(),
        );
        assert_eq!(em_reply_status(reply), 1);
        em_reply_free(reply);
        let close = std::ffi::CString::new("MesaClose").unwrap();
        let reply = em_call(close.as_ptr(), &handle, 1, input.as_ptr(), input.len());
        assert_eq!(em_reply_status(reply), 0);
        em_reply_free(reply);
        assert!(em_handle_charge(handle) >= std::mem::size_of::<Handle>());
        let reply = em_call(op.as_ptr(), &handle, 1, input.as_ptr(), input.len());
        assert_eq!(em_reply_status(reply), 1);
        em_reply_free(reply);
        em_handle_free(handle.cast());
    }
}
/// The registry and the bridge hold the same names, and the reference has
/// each of them.
#[test]
fn the_registry_the_bridge_and_the_reference_hold_the_same_names() {
    let registry = include_str!("../include/ops.def");
    let reference = include_str!("../API.md");
    let mut names = std::collections::BTreeSet::new();
    for line in registry.lines().filter(|l| l.starts_with("MESA_OP")) {
        let name = line
            .strip_prefix("MESA_OP(\"Mesa")
            .unwrap()
            .strip_suffix("\")")
            .unwrap();
        assert!(names.insert(name), "duplicate {name}");
        assert!(module(name).is_some(), "{name} does not run");
        assert!(
            reference.contains(&format!("| `{name}` |")),
            "undocumented {name}"
        );
    }
    assert_eq!(names.len(), LIVE);
    assert_eq!(
        dispatch("Kind", &mut vec![], &r([])).err().as_deref(),
        Some("unknown Mesa operation")
    );
}
/// How many operations there are. Change it with `operations.rs`.
const LIVE: usize = 27;
