#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "renamehub/planner.hpp"
#include "renamehub/rules.hpp"

namespace rh {

// OPS-006: collect the latest file of every model/group.
// OPS-005: flatten / normalise a directory tree into a target root.
//
// Both entry points are planning-only: they never create, rename, move, copy
// or delete anything on disk. The returned targets can later be handed to the
// same planner/executor that consumes rh::BuildPlan() output. dry_run is
// echoed for API/UI parity; it does not change the read-only behaviour.

// Which timestamp decides the latest file of a group. When the requested
// timestamp is unavailable the other one is used and time_fallback is set.
enum class CollectTimeBasis {
  Modified,  // last write time (default)
  Created,   // creation time
};

const char* CollectTimeBasisName(CollectTimeBasis basis);

// What a group key falls back to when group_regex is empty or does not match.
enum class GroupFallback {
  ParentDirectory,  // containing folder name; file name when unavailable
  FileName,         // whole file name, including extension
};

// Planning outcome for one collected or flattened source. Mirrors planner's
// PlanState; planner's Unchanged is reported as Skipped with code
// "target_unchanged".
enum class CollectStatus {
  Ready,
  Conflict,
  Error,
  Skipped,
};

const char* CollectStatusName(CollectStatus status);

// ---------------------------------------------------------------------------
// Collect latest version per group (OPS-006)
// ---------------------------------------------------------------------------

struct CollectOptions {
  // ECMAScript regex. The first capture group is the group key; a regex
  // without capture groups uses the whole match. An empty regex skips
  // matching and applies group_fallback to every file.
  // Matching runs on the file name unless group_from_path is true, in which
  // case the full UTF-8 path (native Windows separators) is searched.
  std::string group_regex;
  bool group_from_path = false;
  bool group_case_insensitive = false;
  GroupFallback group_fallback = GroupFallback::ParentDirectory;

  CollectTimeBasis time_basis = CollectTimeBasis::Modified;

  // Reuses planner's options. "copy"/"move" place the selected latest file
  // into output.dir; "inplace" renames it in its own folder. The default is
  // "copy" so that setting only output.dir collects into that directory.
  // output.dir must be an existing absolute directory for copy/move (planner
  // semantics). The directory is never created by this module.
  OutputOptions output{"copy"};
  ConflictOptions conflict;  // fail | skip | suffix | replace

  // Applied to the selected latest files only. Empty rules keep file names.
  RuleSet rules;

  // Echoed in the result; planning never writes regardless of this value.
  bool dry_run = true;

  // Upper bound on the number of input sources; 0 uses the default (100000).
  std::size_t max_sources = 100000;
};

struct CollectItem {
  std::size_t index = 0;  // position in the original sources list
  std::string source;     // absolute source path
  std::string group;      // group key; empty for invalid sources
  // selected == is_latest && status != Skipped. A latest file that is skipped
  // by the conflict policy (skip) or that already sits at its target path has
  // is_latest=true and selected=false; use is_latest to find the group winner.
  bool selected = false;
  bool is_latest = false;      // newest member of its group (time, then path)
  // Selection compares full Windows FILETIME (100 ns) precision; the numeric
  // time fields below are Unix seconds for display and JSON.
  std::int64_t modified = 0;   // last-write time, Unix seconds UTC
  std::int64_t created = 0;    // creation time, Unix seconds UTC; 0 if unknown
  std::int64_t time_value = 0; // value compared when choosing the latest
  std::string modified_iso;    // ISO-8601 UTC; empty when unavailable
  std::string created_iso;     // ISO-8601 UTC; empty when unavailable
  std::string time_iso;        // ISO-8601 UTC of time_value
  // Requested time_basis was unavailable; the other available timestamp was
  // used instead.
  bool time_fallback = false;
  // True when the latest timestamp was tied and the winner was chosen by the
  // deterministic path tie-break (lexicographically greatest normalized path).
  bool tie_break = false;
  std::string new_name;  // planned name after rules (empty when not planned)
  std::string target;    // planned target path (empty when not planned)
  CollectStatus status = CollectStatus::Error;
  std::string code;    // machine-readable reason code
  std::string reason;  // human-readable explanation
  bool replace_existing = false;
};

struct CollectSummary {
  std::size_t groups = 0;
  std::size_t selected = 0;
  std::size_t skipped = 0;
  std::size_t ready = 0;
  std::size_t conflict = 0;
  std::size_t error = 0;
  std::size_t tied_groups = 0;  // groups whose latest timestamp was tied
  std::size_t replace = 0;      // ready items planned to replace a target
};

struct CollectResult {
  // False only for call-level failures (invalid options, regex or limits).
  // Per-item problems are reported in items and summary.error.
  bool ok = true;
  bool dry_run = true;
  CollectTimeBasis time_basis = CollectTimeBasis::Modified;
  std::string group_regex;
  std::vector<CollectItem> items;  // one item per input source, input order
  CollectSummary summary;
  std::string code;     // call-level failure code
  std::string message;  // call-level failure message
};

// Groups the sources, keeps the newest file of each group and plans its
// target. Sources must be absolute paths to regular files; invalid sources
// (missing, relative, directory) become error items. Ordering is stable:
// items follow the input order; within a group the latest is the greatest
// time_value and, on a timestamp tie, the lexicographically greatest
// normalized path (so "A型-v2.pdf" beats "A型-v1.pdf"). The selected latest
// files are planned in input order with BuildPlan(), so conflict policies,
// suffix naming and rename rules match the planner.
CollectResult CollectLatest(const std::vector<std::string>& sources,
                            const CollectOptions& options = {});

// ---------------------------------------------------------------------------
// Flatten / directory normalisation (OPS-005)
// ---------------------------------------------------------------------------

enum class FlattenLayout {
  Flatten,           // every file lands directly in output.dir
  PreserveRelative,  // output.dir + path relative to source_root / common root
};

const char* FlattenLayoutName(FlattenLayout layout);

struct FlattenOptions {
  // Flatten always targets output.dir, so mode must be "move" or "copy".
  // The default is "move"; "inplace" is rejected.
  OutputOptions output{"move"};
  ConflictOptions conflict;  // fail | skip | suffix | replace
  RuleSet rules;             // optional rename, applied to mapped files
  bool dry_run = true;

  FlattenLayout layout = FlattenLayout::Flatten;

  // Used by PreserveRelative. Empty means: infer the common ancestor of the
  // input sources (a single directory source is its own root). Must be an
  // absolute existing directory when provided.
  std::string source_root;

  // Directory sources are scanned recursively when true (files only; hidden
  // and system entries are skipped by ScanDirectoryTree).
  bool recursive = true;
  int max_entries = 50000;  // per directory scan; ScanDirectoryTree caps at 50000

  // PreserveRelative only. When a target subdirectory is missing, planning
  // follows planner semantics and reports "target_parent_missing" unless this
  // is true. With true the caller/executor must create the missing folders.
  bool allow_missing_target_parents = false;

  // Upper bound on the number of flattened files; 0 uses the default (100000).
  std::size_t max_sources = 100000;
};

struct FlattenItem {
  std::size_t index = 0;       // position in the flattened item list
  std::string source;          // mapped file path (or invalid input path)
  std::string origin;          // input source (file or directory) it came from
  std::string relative_path;   // file name (Flatten) or relative path
  bool from_directory = false;
  std::string new_name;        // planned name after rules
  std::string target;          // planned target path
  CollectStatus status = CollectStatus::Error;
  std::string code;
  std::string reason;
  bool replace_existing = false;
};

struct FlattenSummary {
  std::size_t total = 0;
  std::size_t ready = 0;
  std::size_t skipped = 0;
  std::size_t conflict = 0;
  std::size_t error = 0;
  std::size_t replace = 0;
};

struct FlattenResult {
  bool ok = true;         // false only for call-level failures
  bool dry_run = true;
  bool truncated = false; // a directory scan hit max_entries
  FlattenLayout layout = FlattenLayout::Flatten;
  std::string source_root;  // root used for PreserveRelative (may be inferred)
  std::vector<FlattenItem> items;
  FlattenSummary summary;
  std::string code;
  std::string message;
};

// Maps files from nested directories into a target root. Each source may be
// an absolute file path or an absolute directory path (scanned recursively).
// In Flatten layout targets are output.dir / file name; duplicate names are
// handled by the conflict policy (fail -> duplicate_target, skip, suffix,
// replace) exactly like the planner. In PreserveRelative layout targets are
// output.dir / relative path. Targets are planned in input/scan order; the
// numbering rule index follows that order. The module never writes to disk.
FlattenResult Flatten(const std::vector<std::string>& sources,
                      const FlattenOptions& options = {});

// Reuses the latest selection of a CollectLatest() result: every item with
// is_latest == true is mapped again into options.output.dir. Previous target
// and conflict results are ignored and recomputed.
FlattenResult Flatten(const CollectResult& collected,
                      const FlattenOptions& options = {});

}  // namespace rh
