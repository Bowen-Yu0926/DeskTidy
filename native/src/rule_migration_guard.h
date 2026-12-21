#pragma once

// Legacy rule-migration prompt transaction (AUDIT5 P1).
//
// Header-only pure logic, unit-tested headless on Linux:
// tests/test_audit5_small_fixes.cpp.
//
// The "prompted" marker used to be written before the toast was shown
// (and even when there was nothing to migrate), so an unseen toast or an
// empty-rules first run permanently suppressed the prompt. Marker
// semantics are now "the user decided": it is written only after an
// explicit confirm (migration saved) or an explicit decline in the
// confirm dialog. A toast that expires unseen, a process exit before
// the click, and a failed save all leave the marker absent so the next
// startup prompts again. Empty legacy sets never write it, so importing
// old rules later still prompts.
//
// Save order is part of the same transaction: persist the migrated maps
// first and only then commit them to memory. If the second save fails,
// the first file is rolled back to the pre-migration contents and the
// in-memory rules never changed — memory, disk and prompt stay in sync.

#include <map>
#include <string>
#include <vector>

#include "rule_match_guard.h"

namespace rulemig {

enum class PromptOutcome {
  // Toast shown but not clicked (expired / replaced / process exited).
  Unseen,
  // User clicked through and declined in the confirm dialog.
  Declined,
  // User confirmed and both rule files saved.
  Migrated,
  // User confirmed but a save failed; nothing was committed.
  SaveFailed,
  // Nothing legacy to migrate.
  NothingToMigrate,
};

inline bool ShouldWritePromptedMarker(PromptOutcome outcome) {
  return outcome == PromptOutcome::Declined ||
         outcome == PromptOutcome::Migrated;
}

// What the caller must do after attempting the two saves, in order:
// SaveRules(next) then, only if filename rules changed,
// SaveFilenameRules(next_fn). `filename_save_attempted` is false when
// the filename map needed no change (its save is skipped entirely).
enum class SavePlan {
  CommitMemoryAndMarker,
  // First save failed: memory untouched, nothing on disk changed.
  AbortNothingChanged,
  // Second save failed after the first landed: rewrite the first file
  // with the pre-migration rules, keep memory untouched, no marker.
  RollbackFirstFile,
};

inline SavePlan PlanAfterSaves(bool rules_saved, bool filename_changed,
                               bool filename_saved) {
  if (!rules_saved) {
    return SavePlan::AbortNothingChanged;
  }
  if (filename_changed && !filename_saved) {
    return SavePlan::RollbackFirstFile;
  }
  return SavePlan::CommitMemoryAndMarker;
}

// Deduplicate legacy patterns for the prompt count/list, preserving
// first-seen order (the same pattern can sit in both rule maps).
inline std::vector<std::wstring> DedupPatterns(
    const std::vector<std::wstring>& patterns) {
  std::vector<std::wstring> out;
  for (const auto& pat : patterns) {
    bool seen = false;
    for (const auto& kept : out) {
      if (kept == pat) {
        seen = true;
        break;
      }
    }
    if (!seen) {
      out.push_back(pat);
    }
  }
  return out;
}

struct FilenameMigration {
  std::map<std::string, std::vector<std::wstring>> rules;
  int migrated = 0;
  int skipped = 0;
  bool changed = false;
};

// Rewrite legacy plain patterns in filename_rules to *pat* globs. When
// the glob already exists in the same category the legacy entry is
// dropped instead of duplicated (the glob already covers it) and
// counted as skipped.
inline FilenameMigration MigrateFilenameRules(
    const std::map<std::string, std::vector<std::wstring>>& input) {
  FilenameMigration out;
  out.rules = input;
  for (auto& kv : out.rules) {
    const std::vector<std::wstring> original = kv.second;
    std::vector<std::wstring> next;
    next.reserve(original.size());
    for (const auto& pat : original) {
      if (!rule_match::IsLegacyBoundaryPattern(pat)) {
        next.push_back(pat);
        continue;
      }
      const std::wstring glob = rule_match::LegacySubstringGlob(pat);
      bool glob_present = false;
      for (const auto& existing : original) {
        if (existing == glob) {
          glob_present = true;
          break;
        }
      }
      if (!glob_present) {
        for (const auto& emitted : next) {
          if (emitted == glob) {
            glob_present = true;
            break;
          }
        }
      }
      if (glob_present) {
        ++out.skipped;
        out.changed = true;  // legacy entry dropped
        continue;
      }
      next.push_back(glob);
      ++out.migrated;
      out.changed = true;
    }
    kv.second = std::move(next);
  }
  return out;
}

}  // namespace rulemig
