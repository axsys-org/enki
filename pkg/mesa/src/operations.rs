/// The operations that run. `include/ops.def` also holds every name that
/// ever ran: a retired name keeps its number and answers "unknown".
fn module(op: &str) -> Option<&'static str> {
    match op {
        "Close" => Some("common"),
        "Kind" => Some("common"),
        "Config" => Some("engine"),
        "ConfigFields" => Some("engine"),
        "PacketNames" => Some("primitives"),
        "EngineConfigured" => Some("host"),
        "EngineStep" => Some("host"),
        "EngineSpace" => Some("host"),
        "Endpoint" => Some("host"),
        "EndpointSocket" => Some("host"),
        "EndpointStep" => Some("host"),
        "WaitReadable" => Some("host"),
        "Resolve" => Some("host"),
        "Authority" => Some("host"),
        "AuthorityStep" => Some("host"),
        "AuthorityPeer" => Some("host"),
        "AuthoritySync" => Some("host"),
        "Keys" => Some("host"),
        "KeysImport" => Some("host"),
        "KeysStep" => Some("host"),
        "KeysSync" => Some("host"),
        "Persist" => Some("host"),
        "Remove" => Some("host"),
        "NamePass" => Some("identity"),
        "Prefix" => Some("identity"),
        _ => None,
    }
}
