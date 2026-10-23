#include "util/crash_point.h"

#include <unistd.h>

#include <cstdlib>
#include <string>

namespace durablekv {
namespace {

struct Armed {
  bool initialized = false;
  std::string name;
  int remaining = 0;
};

Armed& armed() {
  static Armed a;
  if (!a.initialized) {
    a.initialized = true;
    if (const char* env = std::getenv("DURABLEKV_CRASH_AT"); env != nullptr && *env != '\0') {
      std::string spec(env);
      const auto colon = spec.find(':');
      a.name = spec.substr(0, colon);
      a.remaining = colon == std::string::npos ? 1 : std::atoi(spec.c_str() + colon + 1);
    }
  }
  return a;
}

}  // namespace

void crash_point(std::string_view name) {
  Armed& a = armed();
  if (a.remaining <= 0 || a.name != name) return;
  if (--a.remaining == 0) ::_exit(kCrashExitCode);
}

namespace testing {

void arm_crash_point(std::string_view name, int nth) {
  Armed& a = armed();
  a.name = std::string(name);
  a.remaining = nth;
}

void disarm_crash_points() {
  Armed& a = armed();
  a.name.clear();
  a.remaining = 0;
}

}  // namespace testing
}  // namespace durablekv
