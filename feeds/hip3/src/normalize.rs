use serde_json::{json, Value};

/// Stable local event envelope strategies can parse.
pub fn normalized_event(kind: &str, payload: Value) -> String {
    json!({
        "v": 1,
        "kind": kind,
        "payload": payload,
    })
    .to_string()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn envelope_is_json_object() {
        let line = normalized_event("book", json!({"coin":"BTC","bids":[]}));
        let value: Value = serde_json::from_str(&line).unwrap();
        assert_eq!(value["v"], 1);
        assert_eq!(value["kind"], "book");
    }
}
