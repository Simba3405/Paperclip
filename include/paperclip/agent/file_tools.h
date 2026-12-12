// paperclip/include/paperclip/agent/file_tools.h
// Auditable, bounded filesystem tools (stat / mkdir / copy_file).
//
// Kept out of tools.cpp so the file-tool surface stays small and reviewable:
// tools.cpp only calls registerFileTools() from ToolRegistry::registerBuiltins().
//
// Safety contract:
//   - stat is read-only and metadata-only (never reads file content, never recurses).
//   - mkdir creates exactly ONE directory; parents must already exist; never
//     overwrites/merges an existing path; refuses reparse points (symlink/junction).
//   - copy_file copies ONE regular file with a byte cap; refuses directories,
//     reparse-point sources and reparse-point destinations; never silently
//     overwrites (explicit overwrite="true" required); destination parent must exist.
//   - mkdir/copy_file require ToolPolicy::allowFileWrite; all tools honour dryRun.
// Every successful mutation is recorded in the session log for audit.
#pragma once

namespace pc {

class ToolRegistry;

// Idempotently register stat, mkdir and copy_file (no-op when already present).
void registerFileTools(ToolRegistry& registry);

}  // namespace pc
