// durablekv_inspect: read-only snapshot of a database directory.
//
//   durablekv_inspect <dir> [--html out.html] [--json] [--events events.jsonl] [--watch]
//                           [--memtable-bytes=N] [--l0-trigger=N] [--l1-bytes=N] [--multiplier=N]
//
// It never opens the database: it takes no lock, writes nothing inside <dir>, and reads
// only the MANIFEST (replaced atomically, so always consistent), the WAL (replay is
// read-only) and, optionally, the event log written by Options::event_log_path. It is a
// separate executable, so it adds no code or cost to the engine's put/get path.
//
// With no output flag it prints a text summary. --html writes one self-contained page
// (data embedded, no server, no network); --watch rewrites it every second and the page
// refreshes itself.
#include <unistd.h>

#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "compaction.h"
#include "events.h"
#include "storage/file.h"
#include "version.h"
#include "viewer_template.h"
#include "wal.h"

namespace {

using namespace durablekv;

struct Args {
  fs::path dir;
  std::string html;
  std::string events;
  bool json = false;
  bool watch = false;
  uint64_t memtable_bytes = 4 << 20;
  CompactionConfig cfg;
};

constexpr size_t kMaxEvents = 2000;

uint64_t level_target(const CompactionConfig& c, int level) {
  uint64_t target = c.l1_target_bytes;
  for (int i = 1; i < level; ++i) target *= static_cast<uint64_t>(c.multiplier);
  return target;
}

std::string num(uint64_t v) { return std::to_string(v); }

std::string fixed(double v) {
  char buf[48];
  std::snprintf(buf, sizeof(buf), "%.4f", v);
  return buf;
}

// Complete JSON-object lines from the event log (a half-written last line is skipped).
std::vector<std::string> read_events(const std::string& path) {
  std::vector<std::string> out;
  if (path.empty()) return out;
  std::string text;
  if (!read_file(path, &text).ok()) return out;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) break;
    std::string line = text.substr(pos, nl - pos);
    pos = nl + 1;
    if (line.size() > 1 && line.front() == '{' && line.back() == '}') out.push_back(std::move(line));
  }
  if (out.size() > kMaxEvents) out.erase(out.begin(), out.end() - static_cast<long>(kMaxEvents));
  return out;
}

Status build_json(const Args& a, std::string* json, VersionState* v_out) {
  VersionState v;
  bool exists = false;
  Status s = read_manifest(a.dir, &v, &exists);
  if (!s.ok()) return s;
  if (!exists) return Status::NotFound("no MANIFEST in " + a.dir.string());
  if (v_out != nullptr) *v_out = v;

  std::string out = "{";
  out += "\"dir\":" + json_quote(a.dir.string());
  out += ",\"generated_ms\":" +
         num(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::system_clock::now().time_since_epoch())
                                       .count()));
  out += ",\"next_file_no\":" + num(v.next_file_no);
  out += ",\"last_seq\":" + num(v.last_seq);
  out += ",\"log_no\":" + num(v.log_no);
  out += ",\"config\":{\"memtable_bytes\":" + num(a.memtable_bytes) +
         ",\"l0_trigger\":" + std::to_string(a.cfg.l0_trigger) +
         ",\"l1_bytes\":" + num(a.cfg.l1_target_bytes) +
         ",\"multiplier\":" + std::to_string(a.cfg.multiplier) + "}";

  out += ",\"levels\":[";
  for (int level = 0; level < kNumLevels; ++level) {
    const auto& files = v.levels[static_cast<size_t>(level)];
    if (level > 0) out += ",";
    out += "{\"level\":" + std::to_string(level);
    out += ",\"bytes\":" + num(v.level_bytes(level));
    out += ",\"target\":" + (level == 0 ? std::string("0") : num(level_target(a.cfg, level)));
    out += ",\"score\":" + fixed(level_score(v, a.cfg, level));
    out += ",\"files\":[";
    for (size_t i = 0; i < files.size(); ++i) {
      const FileMeta& f = files[i];
      if (i > 0) out += ",";
      out += "{\"n\":" + num(f.number) + ",\"size\":" + num(f.size) + ",\"entries\":" +
             num(f.entries) + ",\"smallest\":" + json_quote(f.smallest) +
             ",\"largest\":" + json_quote(f.largest) + "}";
    }
    out += "]}";
  }
  out += "]";

  // WAL files: replay is read-only. The newest live WAL approximates the memtable's fill.
  out += ",\"wals\":[";
  bool first = true;
  std::error_code ec;
  std::vector<std::pair<uint64_t, fs::path>> wals;
  for (const auto& entry : fs::directory_iterator(a.dir, ec)) {
    const std::string name = entry.path().filename().string();
    if (entry.path().extension() != ".wal") continue;
    uint64_t number = 0;
    if (std::from_chars(name.data(), name.data() + name.find('.'), number).ec != std::errc()) continue;
    wals.emplace_back(number, entry.path());
  }
  std::sort(wals.begin(), wals.end());
  for (const auto& [number, path] : wals) {
    WalReplayStats rs;
    const Status ws = replay_wal(path, [](const WalRecord&) { return Status::OK(); }, &rs);
    if (!first) out += ",";
    first = false;
    out += "{\"n\":" + num(number) + ",\"live\":" + (number >= v.log_no ? "true" : "false") +
           ",\"records\":" + num(rs.records) + ",\"valid_bytes\":" + num(rs.valid_bytes) +
           ",\"file_bytes\":" + num(rs.file_bytes) + ",\"stop_reason\":" +
           json_quote(ws.ok() ? rs.stop_reason : ws.to_string()) + "}";
  }
  out += "]";

  out += ",\"events\":[";
  const auto events = read_events(a.events);
  for (size_t i = 0; i < events.size(); ++i) {
    if (i > 0) out += ",";
    out += events[i];
  }
  out += "]}";
  *json = std::move(out);
  return Status::OK();
}

std::string replace_all(std::string text, const std::string& from, const std::string& to) {
  for (size_t pos = text.find(from); pos != std::string::npos; pos = text.find(from, pos + to.size())) {
    text.replace(pos, from.size(), to);
  }
  return text;
}

std::string render_html(const std::string& json, bool watch) {
  // "</" inside the JSON could close the <script> tag early; "<\/" is the same JSON string.
  std::string safe = replace_all(json, "</", "<\\/");
  std::string html = kViewerTemplate;
  html = replace_all(html, "__DKV_REFRESH__",
                     watch ? "<meta http-equiv=\"refresh\" content=\"1\">" : "");
  const size_t at = html.find("__DKV_DATA__");
  if (at != std::string::npos) html.replace(at, std::strlen("__DKV_DATA__"), safe);
  return html;
}

std::string human(uint64_t b) {
  char buf[48];
  if (b >= (1u << 20)) std::snprintf(buf, sizeof(buf), "%.1f MiB", static_cast<double>(b) / 1048576.0);
  else if (b >= 1024) std::snprintf(buf, sizeof(buf), "%.1f KiB", static_cast<double>(b) / 1024.0);
  else std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(b));
  return buf;
}

void print_summary(const Args& a, const VersionState& v) {
  std::printf("%s   next_file_no=%llu last_seq=%llu log_no=%llu\n", a.dir.c_str(),
              static_cast<unsigned long long>(v.next_file_no),
              static_cast<unsigned long long>(v.last_seq), static_cast<unsigned long long>(v.log_no));
  std::printf("level  files       bytes   score\n");
  for (int level = 0; level < kNumLevels; ++level) {
    const auto& files = v.levels[static_cast<size_t>(level)];
    std::printf("  L%d   %5zu  %10s   %.2f\n", level, files.size(),
                human(v.level_bytes(level)).c_str(), level_score(v, a.cfg, level));
  }
}

bool parse_u64(const char* s, uint64_t* out) {
  return std::from_chars(s, s + std::strlen(s), *out).ec == std::errc();
}

}  // namespace

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto value_of = [&](const char* flag) -> const char* {
      const size_t n = std::strlen(flag);
      return arg.compare(0, n, flag) == 0 ? arg.c_str() + n : nullptr;
    };
    uint64_t n = 0;
    if (arg == "--json") a.json = true;
    else if (arg == "--watch") a.watch = true;
    else if (arg == "--html" && i + 1 < argc) a.html = argv[++i];
    else if (arg == "--events" && i + 1 < argc) a.events = argv[++i];
    else if (const char* v = value_of("--memtable-bytes="); v && parse_u64(v, &n)) a.memtable_bytes = n;
    else if (const char* v2 = value_of("--l0-trigger="); v2 && parse_u64(v2, &n)) a.cfg.l0_trigger = static_cast<int>(n);
    else if (const char* v3 = value_of("--l1-bytes="); v3 && parse_u64(v3, &n)) a.cfg.l1_target_bytes = n;
    else if (const char* v4 = value_of("--multiplier="); v4 && parse_u64(v4, &n)) a.cfg.multiplier = static_cast<int>(n);
    else if (arg[0] != '-' && a.dir.empty()) a.dir = arg;
    else {
      std::fprintf(stderr,
                   "usage: %s <dir> [--html out.html] [--json] [--events log.jsonl] [--watch]\n"
                   "          [--memtable-bytes=N] [--l0-trigger=N] [--l1-bytes=N] [--multiplier=N]\n",
                   argv[0]);
      return 2;
    }
  }
  if (a.dir.empty() || a.cfg.l0_trigger < 1 || a.cfg.multiplier < 2) {
    std::fprintf(stderr, "a directory is required (see --help style usage above)\n");
    return 2;
  }
  if (a.watch && a.html.empty()) {
    std::fprintf(stderr, "--watch needs --html\n");
    return 2;
  }

  do {
    std::string json;
    VersionState v;
    const Status s = build_json(a, &json, &v);
    if (!s.ok()) {
      std::fprintf(stderr, "inspect: %s\n", s.to_string().c_str());
      if (!a.watch) return 1;  // in watch mode a transient failure just retries
    } else {
      if (a.json) std::puts(json.c_str());
      if (!a.html.empty()) {
        const Status w = write_file_atomic(a.html, render_html(json, a.watch));
        if (!w.ok()) {
          std::fprintf(stderr, "inspect: %s\n", w.to_string().c_str());
          return 1;
        }
        if (!a.watch) std::printf("wrote %s\n", a.html.c_str());
      }
      if (!a.json && a.html.empty()) print_summary(a, v);
    }
    if (a.watch) std::this_thread::sleep_for(std::chrono::seconds(1));
  } while (a.watch);
  return 0;
}
