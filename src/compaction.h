// Leveled compaction policy (which files to merge). The merge itself runs in database.cpp.
//
// Scores: L0 = file count / l0_trigger; Ln = bytes / target(n), with target(1) =
// l1_target_bytes and target(n+1) = target(n) * multiplier. The level with the highest
// score >= 1 is compacted into the next level. The last level is never a source.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "format.h"
#include "version.h"

namespace durablekv {

struct CompactionConfig {
  int l0_trigger = 4;
  uint64_t l1_target_bytes = 10 << 20;
  int multiplier = 10;
};

struct CompactionPlan {
  int source_level = 0;
  int output_level = 1;
  std::array<std::vector<FileMeta>, kNumLevels> inputs;  // by level
  // A single file with nothing to merge against just changes level: no I/O.
  bool trivial_move = false;
  // Safe only when no deeper level could hold an older version of an input key.
  bool drop_tombstones = false;

  uint64_t input_bytes() const;
  size_t input_files() const;
};

double level_score(const VersionState& v, const CompactionConfig& c, int level);

// Per-level key after which the next Ln compaction starts, so that compactions rotate
// through the key space instead of always picking the first file.
using CompactPointers = std::array<std::string, kNumLevels>;

std::optional<CompactionPlan> pick_compaction(const VersionState& v, const CompactionConfig& c,
                                              CompactPointers* pointers);

// Merges every file into the deepest non-empty level (at least L1).
std::optional<CompactionPlan> plan_full_compaction(const VersionState& v);

// Applies a finished plan to v: removes the inputs, adds outputs to the output level.
void apply_compaction(VersionState* v, const CompactionPlan& plan,
                      const std::vector<FileMeta>& outputs);

}  // namespace durablekv
