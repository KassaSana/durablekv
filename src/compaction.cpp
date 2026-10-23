#include "compaction.h"

#include <algorithm>
#include <unordered_set>

namespace durablekv {
namespace {

uint64_t level_target(const CompactionConfig& c, int level) {
  uint64_t target = c.l1_target_bytes;
  for (int i = 1; i < level; ++i) target *= static_cast<uint64_t>(c.multiplier);
  return target;
}

void key_range(const CompactionPlan& p, std::string* lo, std::string* hi) {
  bool first = true;
  for (const auto& level : p.inputs) {
    for (const FileMeta& f : level) {
      if (first || f.smallest < *lo) *lo = f.smallest;
      if (first || f.largest > *hi) *hi = f.largest;
      first = false;
    }
  }
}

// Tombstones can be dropped only if no level below the output holds data in the range;
// otherwise dropping the tombstone would resurrect an older value underneath it.
bool is_bottommost(const VersionState& v, const CompactionPlan& p) {
  std::string lo;
  std::string hi;
  key_range(p, &lo, &hi);
  for (int level = p.output_level + 1; level < kNumLevels; ++level) {
    if (!overlapping_files(v.levels[static_cast<size_t>(level)], lo, hi).empty()) return false;
  }
  return true;
}

}  // namespace

uint64_t CompactionPlan::input_bytes() const {
  uint64_t total = 0;
  for (const auto& level : inputs) {
    for (const FileMeta& f : level) total += f.size;
  }
  return total;
}

size_t CompactionPlan::input_files() const {
  size_t n = 0;
  for (const auto& level : inputs) n += level.size();
  return n;
}

double level_score(const VersionState& v, const CompactionConfig& c, int level) {
  if (level == 0) {
    return static_cast<double>(v.levels[0].size()) / static_cast<double>(c.l0_trigger);
  }
  return static_cast<double>(v.level_bytes(level)) /
         static_cast<double>(level_target(c, level));
}

std::optional<CompactionPlan> pick_compaction(const VersionState& v, const CompactionConfig& c,
                                              CompactPointers* pointers) {
  int best = -1;
  double best_score = 1.0;
  for (int level = 0; level < kNumLevels - 1; ++level) {
    const double score = level_score(v, c, level);
    if (score >= best_score) {
      best = level;
      best_score = score;
    }
  }
  if (best < 0) return std::nullopt;

  CompactionPlan p;
  p.source_level = best;
  p.output_level = best + 1;
  const auto src = static_cast<size_t>(best);
  const auto dst = static_cast<size_t>(best + 1);

  if (best == 0) {
    // L0 files overlap each other, so all of them move down together; otherwise an
    // older L0 version could end up shadowing a newer one left behind.
    p.inputs[0] = v.levels[0];
  } else {
    // Pick the first file past the compact pointer (wrapping around).
    const auto& files = v.levels[src];
    const std::string& ptr = (*pointers)[src];
    auto it = std::find_if(files.begin(), files.end(),
                           [&](const FileMeta& f) { return ptr.empty() || f.smallest > ptr; });
    if (it == files.end()) it = files.begin();
    p.inputs[src] = {*it};
    (*pointers)[src] = it->largest;
  }

  std::string lo;
  std::string hi;
  key_range(p, &lo, &hi);
  p.inputs[dst] = overlapping_files(v.levels[dst], lo, hi);
  p.trivial_move = p.inputs[src].size() == 1 && p.inputs[dst].empty();
  p.drop_tombstones = !p.trivial_move && is_bottommost(v, p);
  return p;
}

std::optional<CompactionPlan> plan_full_compaction(const VersionState& v) {
  CompactionPlan p;
  p.output_level = 1;
  for (int level = 0; level < kNumLevels; ++level) {
    const auto& files = v.levels[static_cast<size_t>(level)];
    if (!files.empty()) p.output_level = std::max(p.output_level, level);
    p.inputs[static_cast<size_t>(level)] = files;
  }
  if (p.input_files() == 0) return std::nullopt;
  p.source_level = 0;
  p.drop_tombstones = true;  // every file participates, so nothing older can exist
  return p;
}

void apply_compaction(VersionState* v, const CompactionPlan& plan,
                      const std::vector<FileMeta>& outputs) {
  std::unordered_set<uint64_t> removed;
  for (const auto& level : plan.inputs) {
    for (const FileMeta& f : level) removed.insert(f.number);
  }
  for (auto& level : v->levels) {
    std::erase_if(level, [&](const FileMeta& f) { return removed.count(f.number) > 0; });
  }
  auto& out = v->levels[static_cast<size_t>(plan.output_level)];
  out.insert(out.end(), outputs.begin(), outputs.end());
  std::sort(out.begin(), out.end(),
            [](const FileMeta& a, const FileMeta& b) { return a.smallest < b.smallest; });
}

}  // namespace durablekv
