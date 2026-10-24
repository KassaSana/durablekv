// End-to-end test of durablekv_inspect: build a database, run the real tool binary against
// it, and check the output agrees with what the engine reports about itself.
#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>

#include "durablekv/database.h"
#include "storage/file.h"
#include "test_util.h"

#ifndef DURABLEKV_INSPECT_PATH
#error "DURABLEKV_INSPECT_PATH must point at the durablekv_inspect binary"
#endif

namespace durablekv {
namespace {

using testing::TempDir;

std::string run(const std::string& cmd, int* exit_code) {
  std::string out;
  FILE* p = ::popen(cmd.c_str(), "r");
  if (p == nullptr) {
    *exit_code = -1;
    return out;
  }
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), p)) > 0) out.append(buf, n);
  *exit_code = ::pclose(p);
  return out;
}

Options small_options(const std::string& event_log) {
  Options o;
  o.sync_writes = false;
  o.memtable_bytes = 16 * 1024;
  o.l1_target_bytes = 64 * 1024;
  o.target_file_bytes = 16 * 1024;
  o.event_log_path = event_log;
  return o;
}

TEST(Inspect, JsonSnapshotMatchesTheDatabase) {
  TempDir dir;
  const fs::path db_dir = dir.path() / "db";
  const fs::path events = dir.path() / "events.jsonl";
  std::unique_ptr<Database> db;
  ASSERT_TRUE(Database::open(db_dir, small_options(events.string()), &db).ok());
  for (int i = 0; i < 5000; ++i) {
    char key[16];
    std::snprintf(key, sizeof(key), "k%07d", i);
    ASSERT_TRUE(db->put(key, std::string(40, 'v')).ok());
  }
  const Stats st = db->stats();  // the database stays open: the tool must not need the lock

  int code = 0;
  const std::string json = run(std::string(DURABLEKV_INSPECT_PATH) + " " + db_dir.string() +
                                   " --json --events " + events.string(),
                               &code);
  ASSERT_EQ(code, 0) << json;
  ASSERT_FALSE(json.empty());
  EXPECT_EQ(json.front(), '{');

  // File counts per level must match the engine's own view.
  for (size_t level = 0; level < st.files_per_level.size(); ++level) {
    const std::string needle = "{\"level\":" + std::to_string(level) + ",\"bytes\":" +
                               std::to_string(st.bytes_per_level[level]);
    EXPECT_NE(json.find(needle), std::string::npos) << "level " << level << "\n" << json.substr(0, 600);
  }
  EXPECT_NE(json.find("\"kind\":\"flush\""), std::string::npos);
  EXPECT_NE(json.find("\"kind\":\"compaction\""), std::string::npos);
  EXPECT_NE(json.find("\"wals\":[{"), std::string::npos);
}

TEST(Inspect, HtmlIsSelfContainedAndEscapesScriptTerminators) {
  TempDir dir;
  const fs::path db_dir = dir.path() / "db";
  {
    std::unique_ptr<Database> db;
    ASSERT_TRUE(Database::open(db_dir, small_options(""), &db).ok());
    // A key containing </script> must not be able to close the embedded <script> tag.
    for (int i = 0; i < 400; ++i) {
      ASSERT_TRUE(db->put("</script>" + std::to_string(i), std::string(100, 'x')).ok());
    }
    ASSERT_TRUE(db->flush().ok());
  }
  const fs::path html = dir.path() / "view.html";
  int code = 0;
  run(std::string(DURABLEKV_INSPECT_PATH) + " " + db_dir.string() + " --html " + html.string(),
      &code);
  ASSERT_EQ(code, 0);
  std::string page;
  ASSERT_TRUE(read_file(html, &page).ok());
  EXPECT_NE(page.find("DurableKV Inspector"), std::string::npos);
  EXPECT_EQ(page.find("__DKV_DATA__"), std::string::npos);
  // The only URL is the SVG XML namespace identifier, which is never fetched.
  EXPECT_EQ(page.find("<script src"), std::string::npos);
  EXPECT_EQ(page.find("<link"), std::string::npos);
  EXPECT_EQ(page.find("fetch("), std::string::npos);
  EXPECT_EQ(page.find("XMLHttpRequest"), std::string::npos);
  EXPECT_EQ(page.find("https://"), std::string::npos);
  // Exactly the two real script tags: the data block and the viewer code.
  size_t closes = 0;
  for (size_t at = page.find("</script>"); at != std::string::npos; at = page.find("</script>", at + 1)) ++closes;
  EXPECT_EQ(closes, 2u);
}

TEST(Inspect, FailsCleanlyOnMissingDatabase) {
  TempDir dir;
  int code = 0;
  run(std::string(DURABLEKV_INSPECT_PATH) + " " + (dir.path() / "nope").string() + " 2>/dev/null", &code);
  EXPECT_NE(code, 0);
}

TEST(Inspect, DoesNotModifyTheDatabaseDirectory) {
  TempDir dir;
  const fs::path db_dir = dir.path() / "db";
  {
    std::unique_ptr<Database> db;
    ASSERT_TRUE(Database::open(db_dir, small_options(""), &db).ok());
    for (int i = 0; i < 1000; ++i) ASSERT_TRUE(db->put("k" + std::to_string(i), "v").ok());
  }
  auto listing = [&] {
    std::string s;
    for (const auto& e : fs::directory_iterator(db_dir)) {
      s += e.path().filename().string() + ":" + std::to_string(fs::file_size(e.path())) + ";";
    }
    return s;
  };
  const std::string before = listing();
  int code = 0;
  run(std::string(DURABLEKV_INSPECT_PATH) + " " + db_dir.string() + " --json", &code);
  EXPECT_EQ(code, 0);
  EXPECT_EQ(listing(), before);
}

}  // namespace
}  // namespace durablekv
