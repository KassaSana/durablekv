// Optional JSON-lines log of rare engine events (open, flush, compaction) for the
// visualizer. Disabled by default; when disabled the cost is one null-pointer check per
// event. Events fire about once per memtable's worth of writes, never per put/get.
//
// Best effort by design: written with plain write(), never fsynced, and a failure to
// log is swallowed so it can never fail or slow the commit path.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "storage/file.h"

namespace durablekv {

class EventLog {
 public:
  // Returns nullptr when path is empty or cannot be opened (logging is optional).
  static std::unique_ptr<EventLog> open(const std::string& path);

  // Appends {"t":<unix ms>,"kind":"<kind>", ...fields}. Field values must already be
  // valid JSON (numbers, arrays, quoted strings).
  void emit(const char* kind, std::initializer_list<std::pair<const char*, std::string>> fields);

 private:
  File file_;
};

// JSON helpers for building field values.
std::string json_array(const std::vector<uint64_t>& v);
std::string json_quote(const std::string& s);

// Wall-clock-free elapsed milliseconds for duration fields.
class Stopwatch {
 public:
  Stopwatch() : start_(std::chrono::steady_clock::now()) {}
  double millis() const {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_)
        .count();
  }

 private:
  std::chrono::steady_clock::time_point start_;
};

}  // namespace durablekv
