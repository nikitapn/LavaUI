wit_bindgen::generate!({
    path: "../../wit",
    world: "extension",
});

use exports::lava::editor::text_command::{CommandError, EditPlan, Guest, Snapshot, TextEdit};
use lava::editor::logging::log;

struct Trim;

impl Guest for Trim {
    fn run(document: Snapshot) -> Result<EditPlan, CommandError> {
        log("trim trailing whitespace");
        if document.text.is_empty() {
            return Err(CommandError::EmptyDocument);
        }

        let end = document.text.len();
        let start = document.text.trim_end_matches([' ', '\t']).len();
        let edits = if start < end {
            vec![TextEdit {
                start_byte: start as u32,
                end_byte: end as u32,
                replacement: String::new(),
            }]
        } else {
            Vec::new()
        };

        Ok(EditPlan { revision: document.revision, edits })
    }
}

export!(Trim);
