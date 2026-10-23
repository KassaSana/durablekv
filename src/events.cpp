#include "events.h"

#include <cstdio>

namespace durablekv {

std::unique_ptr<EventLog> EventLog::open(const std::string& path) {
  if (path.empty()) return nullptr;
  auto log = std::unique_ptr<EventLog>(new EventLog());
  if (!File::open(path, File::Mode::kAppend, &log->file_).ok()) return nullptr;
  return log;
}

void EventLog::emit(const char* kind,
                    std::initializer_list<std::pair<const char*, std::string>> fields) {
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  std::string line = "{\"t\":" + std::to_string(now) + ",\"kind\":\"" + kind + "\"";
  for (const auto& [name, value] : fields) {
    line += ",\"";
    line += name;
    line += "\":";
    line += value;
  }
  line += "}\n";
  (void)file_.append(line);  // best effort: ignore errors
}

std::string json_array(const std::vector<uint64_t>& v) {
  std::string out = "[";
  for (size_t i = 0; i < v.size(); ++i) {
    if (i > 0) out += ",";
    out += std::to_string(v[i]);
  }
  return out + "]";
}

std::string json_quote(const std::string& s) {
  std::string out = "\"";
  for (char c : s) {
    const auto u = static_cast<unsigned char>(c);
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (u < 0x20 || u >= 0x7f) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x", u);
      out += buf;
    } else {
      out += c;
    }
  }
  return out + "\"";
}

}  // namespace durablekv
