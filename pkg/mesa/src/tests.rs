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
        let op = std::ffi::CString::new("MesaKind").unwrap();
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
/// The registry never loses a name: a saved world holds compiled code that
/// names an operation by its number. A name that runs is in the reference.
/// A retired name answers "unknown".
#[test]
fn the_registry_keeps_every_name_and_the_reference_has_each_that_runs() {
    let registry = include_str!("../include/ops.def");
    let reference = include_str!("../API.md");
    let mut names = std::collections::BTreeSet::new();
    let mut live = 0;
    for line in registry.lines().filter(|l| l.starts_with("MESA_OP")) {
        let name = line
            .strip_prefix("MESA_OP(\"Mesa")
            .unwrap()
            .strip_suffix("\")")
            .unwrap();
        assert!(names.insert(name), "duplicate {name}");
        if module(name).is_some() {
            live += 1;
            assert!(
                reference.contains(&format!("| `{name}` |")),
                "undocumented {name}"
            );
        } else {
            assert_eq!(
                dispatch(name, &mut vec![], &r([])).err().as_deref(),
                Some("unknown Mesa operation"),
                "{name}"
            );
        }
    }
    assert!(names.len() >= 221);
    assert_eq!(live, LIVE);
}
/// How many operations run. Change it with `operations.rs`.
const LIVE: usize = 28;
