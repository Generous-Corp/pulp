//! List the offline audio checks without starting a program.
//! The rows are the data that the native engine and the MCP server list.

use serde_json::{json, Map, Value};
use std::path::Path;

use crate::fallthrough::is_file_executable;
use crate::tool_registry::tools_dir;

const SOURCE: &str = include_str!("../../../tools/audio_validation_catalog.inc");

fn data() -> Value {
    // C++ includes this file as a raw string literal.
    let text = SOURCE
        .trim()
        .strip_prefix("R\"JSON(")
        .and_then(|s| s.strip_suffix(")JSON\""))
        .expect("raw string literal");
    serde_json::from_str(text).expect("audio check catalog")
}

fn contains(dir: &Path, name: &str) -> bool {
    std::fs::read_dir(dir).is_ok_and(|entries| {
        entries.flatten().any(|entry| {
            let path = entry.path();
            // Links to folders are not followed, as in the native listing.
            if entry.file_type().is_ok_and(|t| t.is_dir()) {
                contains(&path, name)
            } else {
                entry.file_name() == name && is_file_executable(&path)
            }
        })
    })
}

fn quality_lab_installed(id: &str) -> bool {
    let wrapper = if cfg!(windows) { "run.bat" } else { "run.sh" };
    let on_path = if cfg!(windows) {
        format!("{id}.exe")
    } else {
        id.to_owned()
    };
    is_file_executable(&tools_dir().join("python-envs").join(id).join(wrapper))
        || contains(&tools_dir().join(id), id)
        || std::env::var_os("PATH").is_some_and(|path| {
            std::env::split_paths(&path)
                .any(|dir| !dir.as_os_str().is_empty() && is_file_executable(&dir.join(&on_path)))
        })
}

fn report(data: &Value, available: bool, lab_installed: bool) -> Value {
    let rows: Vec<Value> = data["operations"]
        .as_array()
        .into_iter()
        .flatten()
        .map(|op| {
            let mcp = op["mcp"].as_str().unwrap_or_default();
            let mut row = Map::new();
            row.insert("id".into(), op["id"].clone());
            row.insert("mcp".into(), json!(!mcp.is_empty()));
            if !mcp.is_empty() {
                row.insert("mcp_operation".into(), json!(mcp));
            }
            row.insert("input".into(), op["input"].clone());
            row.insert("available".into(), json!(available));
            let status = if available {
                "available"
            } else {
                "unavailable"
            };
            row.insert("status".into(), json!(status));
            let next = if available {
                let arguments = op["arguments"].as_str().unwrap_or_default();
                json!(format!("pulp audio validate {arguments}"))
            } else {
                row.insert("reason".into(), data["missing"].clone());
                data["remedy"].clone()
            };
            row.insert("next_step".into(), next);
            Value::Object(row)
        })
        .collect();
    let lab = &data["delegate"];
    let action = if lab_installed {
        "installed"
    } else {
        "missing"
    };
    let mut delegate = json!({
        "id": lab["id"], "installed": lab_installed, "mcp_tool": lab["mcp_tool"],
        "requires_project_for_mcp": lab["requires_project_for_mcp"],
        "next_step": lab[action]});
    if !lab_installed {
        delegate["reason"] = lab["reason"].clone();
    }
    json!({"schema": "pulp.audio.validate-discovery.v1", "exit_code": 0,
           "available": available, "release_checked": false,
           "operations": rows, "delegate": delegate})
}

/// Print the checks. `available` tells whether the engine file is in place.
pub(crate) fn list(options: &[&str], available: bool) -> i32 {
    if let Some(unknown) = options.iter().find(|s| **s != "--json") {
        eprintln!("Unknown option: {unknown} (use --json)");
        return 1;
    }
    let data = data();
    let lab_installed = quality_lab_installed(data["delegate"]["id"].as_str().unwrap_or_default());
    let report = report(&data, available, lab_installed);
    if !options.is_empty() {
        println!("{report}");
        return 0;
    }
    let text = |v: &Value| v.as_str().unwrap_or_default().to_owned();
    for row in report["operations"].as_array().into_iter().flatten() {
        let mcp = row.get("mcp_operation").map_or_else(
            || "CLI only".to_owned(),
            |operation| format!("MCP {}", text(operation)),
        );
        println!("{} ({mcp})  {}", text(&row["id"]), text(&row["input"]));
        if !available {
            println!("  {}", text(&row["reason"]));
        }
        println!("  {}", text(&row["next_step"]));
    }
    println!(
        "audio-quality-lab (MCP pulp_audio_compare in a source project, {})\n  {}\n{}",
        if lab_installed {
            "installed"
        } else {
            "not installed"
        },
        text(&report["delegate"]["next_step"]),
        text(&data["release_note"])
    );
    0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rows_come_from_the_shared_data() {
        let data = data();
        for available in [false, true] {
            let report = report(&data, available, available);
            let rows = report["operations"].as_array().unwrap();
            assert_eq!(rows.len(), data["operations"].as_array().unwrap().len());
            assert!(!rows.is_empty());
            for row in rows {
                assert_eq!(row["available"], available);
                assert_eq!(row.get("reason").is_none(), available);
                assert!(!row["next_step"].as_str().unwrap().is_empty());
            }
            assert_eq!(report["delegate"].get("reason").is_none(), available);
            assert_eq!(report["release_checked"], false);
        }
    }
}
