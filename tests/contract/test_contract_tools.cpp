// Contract cases for the programs: what pffd, pffctl, pff_host and the
// quickstart promise about their command line, their exit code, their output and
// the state directory. Every case runs the real program as its own process.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "../framework.hpp"
#include "../process.hpp"
#include "../support.hpp"
#include "../tmpdir.hpp"
#include "pff/fabric.hpp"
#include "pff/server.hpp"

#if defined(PFF_CTL)

using namespace pff;
using pfftest::ChildProcess;
using pfftest::TempDir;

namespace {

using Words = std::vector<std::string>;

bool contains(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

struct Outcome {
  int code = -1;
  std::string text;
};

// Reads to the end of the output. A blank line and the end both read as an empty
// string, and no program prints several blank lines in a row.
Outcome finish(ChildProcess& child) {
  Outcome outcome;
  int blank = 0;
  while (child.valid() && blank < 4) {
    const std::string line = child.read_line();
    blank = line.empty() ? blank + 1 : 0;
    outcome.text += line + "\n";
  }
  outcome.code = child.wait();
  return outcome;
}

Outcome run(const std::string& program, const Words& arguments) {
  ChildProcess child = ChildProcess::spawn(program, arguments);
  return finish(child);
}

Outcome run_mute(const std::string& program, const Words& arguments) {
  ChildProcess child = ChildProcess::spawn_mute(program, arguments);
  return finish(child);
}

Outcome control(std::uint16_t port, const Words& arguments) {
  Words all = {"--port", std::to_string(port)};
  all.insert(all.end(), arguments.begin(), arguments.end());
  return run(PFF_CTL, all);
}

std::string joined(const Words& words) {
  std::string line;
  for (const std::string& word : words) {
    line += "[" + word + "]";
  }
  return line;
}

// A daemon that serves until it is told to stop or the case ends.
struct Daemon {
  ChildProcess process;
  std::uint16_t port = 0;

  bool start(const std::string& directory, const std::string& wanted = "0") {
    process = ChildProcess::spawn(PFF_DAEMON, {"--dir", directory, "--port", wanted});
    const std::string line = process.read_line();
    if (line.rfind("LISTENING ", 0) != 0) {
      return false;
    }
    port = static_cast<std::uint16_t>(std::stoul(line.substr(10)));
    static_cast<void>(process.read_line());
    return port != 0;
  }
};

// Starts a daemon that has to refuse its command line. One that serves instead is
// ended again, so that the case fails and does not wait for it.
Outcome refused_daemon(const Words& arguments) {
  ChildProcess child = ChildProcess::spawn(PFF_DAEMON, arguments);
  const std::string line = child.read_line();
  if (line.rfind("LISTENING", 0) == 0) {
    child.terminate();
    return Outcome{0, line};
  }
  Outcome outcome = finish(child);
  outcome.text = line + "\n" + outcome.text;
  return outcome;
}

Status install_baseline(Client& client, AlternateSetId id) {
  AuthorityVector advance;
  advance.topology = Generation::from_value(1);
  advance.path_authority = Generation::from_value(1);
  Status status = client.set_authority(advance);
  if (status.ok()) {
    status = client.set_policy(pfftest::make_policy(1));
  }
  if (status.ok()) {
    status = client.set_obligations(pfftest::make_obligations(1));
  }
  if (!status.ok()) {
    return status;
  }
  auto now = client.status();
  if (!now.ok()) {
    return now.status();
  }
  AlternateSet set;
  set.id = id;
  set.generation = Generation::from_value(1);
  set.completeness = SetCompleteness::complete;
  set.candidates.push_back(
      pfftest::make_candidate(PathId::from_value(4100), 0, now.value().authority));
  return client.put_set(set);
}

// Sets the directory for temporary files, for this process and its children.
class TemporaryRoot {
 public:
  explicit TemporaryRoot(const std::string& directory) {
    const char* const names[] = {"TMP", "TEMP", "TMPDIR"};
    for (const char* name : names) {
      saved_.emplace_back(name, read(name));
      write(name, directory);
    }
  }
  ~TemporaryRoot() {
    for (const auto& [name, value] : saved_) {
      write(name.c_str(), value);
    }
  }
  TemporaryRoot(const TemporaryRoot&) = delete;
  TemporaryRoot& operator=(const TemporaryRoot&) = delete;

 private:
#if defined(_WIN32)
  static std::string read(const char* name) {
    char buffer[1024] = {};
    const DWORD length = ::GetEnvironmentVariableA(name, buffer, sizeof(buffer));
    return length < sizeof(buffer) ? std::string(buffer, length) : std::string();
  }
  static void write(const char* name, const std::string& value) {
    ::SetEnvironmentVariableA(name, value.empty() ? nullptr : value.c_str());
  }
#else
  static std::string read(const char* name) {
    const char* const value = std::getenv(name);
    return value == nullptr ? std::string() : std::string(value);
  }
  static void write(const char* name, const std::string& value) {
    if (value.empty()) {
      ::unsetenv(name);
    } else {
      ::setenv(name, value.c_str(), 1);
    }
  }
#endif

  std::vector<std::pair<std::string, std::string>> saved_;
};

}  // namespace

PFF_TEST(tools, fence_refuses_every_number_that_is_not_plain) {
  TempDir dir("fence-number");
  Daemon daemon;
  PFF_REQUIRE(daemon.start(dir.file("state").string()));
  // A fence is durable and cannot be taken back, so a number that is only partly
  // understood must not reach the coordinator. The one with leading zeros is how
  // the tools print path 16.
  for (const char* text : {"12x", "-1", "18446744073709551616", "0000000000000010", " 12", "+12",
                           "1.5", "0x10", "0", "twelve"}) {
    const Outcome outcome = control(daemon.port, {"fence", "--path", text});
    PFF_CHECK_MSG(outcome.code == 2, std::string(text) + ": " + outcome.text);
  }
  const Outcome status = control(daemon.port, {"status"});
  PFF_CHECK_EQ(status.code, 0);
  PFF_CHECK_MSG(contains(status.text, "fences=0"), status.text);
}

PFF_TEST(tools, fence_accepts_the_whole_range_of_identities) {
  TempDir dir("fence-range");
  Daemon daemon;
  PFF_REQUIRE(daemon.start(dir.file("state").string()));
  PFF_CHECK_EQ(control(daemon.port, {"fence", "--path", "1"}).code, 0);
  const Outcome last = control(daemon.port, {"fence", "--path", "18446744073709551615"});
  PFF_CHECK_EQ(last.code, 0);
  PFF_CHECK_MSG(contains(last.text, "fenced=ffffffffffffffff"), last.text);
  PFF_CHECK(contains(control(daemon.port, {"status"}).text, "fences=2"));
}

PFF_TEST(tools, client_does_not_fold_a_port_above_the_range_into_it) {
  TempDir dir("client-port");
  Daemon daemon;
  PFF_REQUIRE(daemon.start(dir.file("state").string()));
  const std::string folded = std::to_string(65536u + daemon.port);
  const Outcome outcome = run(PFF_CTL, {"--port", folded, "shutdown"});
  PFF_CHECK_MSG(outcome.code == 2, outcome.text);
  PFF_CHECK_MSG(control(daemon.port, {"status"}).code == 0, "the daemon was stopped");
}

PFF_TEST(tools, client_refuses_a_wrong_command_line_before_it_connects) {
  TempDir dir("client-line");
  Daemon daemon;
  PFF_REQUIRE(daemon.start(dir.file("state").string()));
  const std::string port = std::to_string(daemon.port);
  const std::vector<Words> wrong = {
      {"--port", port, "fence", "--path", "7", "status"},
      {"--port", port, "fence", "--path", "7", "--path", "8"},
      {"--port", port, "fence", "--path", "7", "--dry-run", "1"},
      {"--port", port, "status", "--path", "7"},
      {"--port", port, "evaluate", "--incumbent", "1"},
      {"--port", port, "promote", "--set", "1"},
      {"--port", port, "lineage", "10"},
      {"--port", port, "lineage", "--limit"},
      {"--port", port, "lineage", "--limit", "ten"},
      {"--port", port, "restart"},
      {"--port", port, "--host", "", "status"},
      {"--port", port, "shutdown", "later"},
      {"status"},
      {"--port", port},
  };
  for (const Words& line : wrong) {
    const Outcome outcome = run(PFF_CTL, line);
    PFF_CHECK_MSG(outcome.code == 2, joined(line) + ": " + outcome.text);
    PFF_CHECK_MSG(!contains(outcome.text, "session="), joined(line) + ": " + outcome.text);
  }
  const Outcome status = control(daemon.port, {"status"});
  PFF_CHECK_EQ(status.code, 0);
  PFF_CHECK_MSG(contains(status.text, "fences=0"), status.text);
}

PFF_TEST(tools, daemon_refuses_a_wrong_command_line_before_it_touches_the_state) {
  TempDir dir("daemon-line");
  const std::filesystem::path state = dir.file("state");
  const std::vector<Words> wrong = {
      {"--port", "70000"},
      {"--port", "1x"},
      {"--port", "-1"},
      {"--port"},
      {"--port", "0", "--port", "0"},
      {"--prot", "0"},
      {"--no-shutdwon"},
      {"--no-shutdown", "false"},
      {"7777"},
      {"--dir", dir.file("other").string()},
      {"--provenance", "reel"},
      {"--bind", "0.0.0.0"},
      {"--bind", "10.1.2.3"},
  };
  for (const Words& line : wrong) {
    Words all = {"--dir", state.string()};
    all.insert(all.end(), line.begin(), line.end());
    const Outcome outcome = refused_daemon(all);
    PFF_CHECK_MSG(outcome.code == 2, joined(line) + ": " + outcome.text);
  }
  PFF_CHECK_MSG(!std::filesystem::exists(state), "the state directory was created");
}

PFF_TEST(tools, daemon_without_a_port_leaves_the_state_alone) {
  TempDir dir("daemon-port");
  const std::string second = dir.file("second").string();
  PFF_CHECK_EQ(run(PFF_HOST, {"--dir", second, "promote", "--set", "1", "--crash", "after-grant"}).code, 9);
  const Outcome before = run(PFF_CTL, {"inspect", "--dir", second});
  PFF_CHECK_MSG(contains(before.text, "attempt id=1 state=AUTHORIZED"), before.text);

  Daemon first;
  PFF_REQUIRE(first.start(dir.file("first").string()));
  const Outcome refused = refused_daemon({"--dir", second, "--port", std::to_string(first.port)});
  PFF_CHECK_MSG(refused.code == 4, refused.text);

  // No new incarnation and no fence for a daemon that never served.
  const Outcome after = run(PFF_CTL, {"inspect", "--dir", second});
  PFF_CHECK_MSG(after.text == before.text, after.text);
}

PFF_TEST(tools, daemon_that_cannot_announce_its_port_does_not_serve) {
  TempDir dir("daemon-mute");
  const Outcome outcome = run_mute(PFF_DAEMON, {"--dir", dir.file("state").string(), "--port", "0"});
  PFF_CHECK_MSG(outcome.code == 6, outcome.text);
}

PFF_TEST(tools, host_refuses_a_wrong_command_line_before_it_touches_the_state) {
  TempDir dir("host-line");
  const std::string state = dir.file("state").string();
  PFF_CHECK_EQ(run(PFF_HOST, {"--dir", state, "promote", "--set", "1", "--crash", "after-grant"}).code, 9);
  const Outcome before = run(PFF_CTL, {"inspect", "--dir", state});
  PFF_CHECK_MSG(contains(before.text, "restarts=1"), before.text);

  const std::vector<Words> wrong = {
      {"verfy"},
      {"verify", "--prob-set", "1"},
      {"verify", "--probe-set", "1x"},
      {"verify", "now"},
      {"prepare"},
      {"prepare", "--set", "-1"},
      {"prepare", "--set", "1", "--paths", "5000"},
      {"prepare", "--set", "1", "--paths", "0"},
      {"promote", "--set", "1", "--crash", "after-grnt"},
      {"promote", "--set", "1", "--set", "2"},
      {"late-effect", "--path", "1000"},
      {"try-open", "--provenance", "reel"},
  };
  for (const Words& line : wrong) {
    Words all = {"--dir", state};
    all.insert(all.end(), line.begin(), line.end());
    const Outcome outcome = run(PFF_HOST, all);
    PFF_CHECK_MSG(outcome.code == 2, joined(line) + ": " + outcome.text);
  }
  const Outcome after = run(PFF_CTL, {"inspect", "--dir", state});
  PFF_CHECK_MSG(after.text == before.text, after.text);
}

PFF_TEST(tools, refused_promotion_is_not_a_success) {
  TempDir dir("promote-refused");
  const std::string state = dir.file("state").string();
  Daemon daemon;
  PFF_REQUIRE(daemon.start(state));
  const Outcome promote = control(daemon.port, {"promote", "--incumbent", "1", "--set", "9"});
  PFF_CHECK_MSG(contains(promote.text, "outcome=REFUSED"), promote.text);
  PFF_CHECK_MSG(promote.code == 5, promote.text);

  for (const char* path : {"1000", "1001", "1002", "1003"}) {
    PFF_CHECK_EQ(control(daemon.port, {"fence", "--path", path}).code, 0);
  }
  PFF_CHECK_EQ(control(daemon.port, {"shutdown"}).code, 0);
  PFF_CHECK_EQ(daemon.process.wait(), 0);
  const Outcome host = run(PFF_HOST, {"--dir", state, "promote", "--set", "1"});
  PFF_CHECK_MSG(contains(host.text, "PROMOTE refused"), host.text);
  PFF_CHECK_MSG(host.code == 7, host.text);
}

PFF_TEST(tools, granted_promotion_and_every_recommendation_succeed) {
  TempDir dir("promote-granted");
  Daemon daemon;
  PFF_REQUIRE(daemon.start(dir.file("state").string()));
  ClientOptions options;
  options.port = daemon.port;
  auto client = Client::connect(options);
  PFF_REQUIRE(client.ok());
  PFF_REQUIRE(install_baseline(*client.value(), AlternateSetId::from_value(31)).ok());

  PFF_CHECK_EQ(control(daemon.port, {"evaluate", "--incumbent", "1", "--set", "9"}).code, 0);
  const Outcome evaluate = control(daemon.port, {"evaluate", "--incumbent", "1", "--set", "31"});
  PFF_CHECK_MSG(evaluate.code == 0, evaluate.text);
  const Outcome promote = control(daemon.port, {"promote", "--incumbent", "1", "--set", "31"});
  PFF_CHECK_MSG(promote.code == 0, promote.text);
  PFF_CHECK_MSG(contains(promote.text, "authority_kind=GRANT"), promote.text);
  PFF_CHECK_MSG(contains(promote.text, "attempt=1"), promote.text);
}

PFF_TEST(tools, inspection_of_a_directory_without_state_is_an_error) {
  TempDir dir("inspect-nothing");
  const Outcome missing = run(PFF_CTL, {"inspect", "--dir", dir.file("stat").string()});
  PFF_CHECK_MSG(missing.code == 3, missing.text);
  PFF_CHECK_MSG(!contains(missing.text, "epoch="), missing.text);
  const Outcome empty = run(PFF_CTL, {"inspect", "--dir", dir.path().string()});
  PFF_CHECK_MSG(empty.code == 3, empty.text);
  PFF_CHECK(!std::filesystem::exists(dir.file("stat")));
}

PFF_TEST(tools, output_that_cannot_be_written_is_an_error) {
  TempDir dir("mute");
  const std::string state = dir.file("state").string();
  PFF_CHECK_EQ(run(PFF_HOST, {"--dir", state, "try-open"}).code, 0);
  const Outcome inspect = run_mute(PFF_CTL, {"inspect", "--dir", state});
  PFF_CHECK_MSG(inspect.code == 6, inspect.text);
  const Outcome verify = run_mute(PFF_HOST, {"--dir", state, "verify"});
  PFF_CHECK_MSG(verify.code == 8, verify.text);
}

PFF_TEST(tools, state_directory_may_have_letters_of_any_language) {
  TempDir dir("letters");
  // Cyrillic, Greek and Japanese: no system code page has all of them.
  const std::string name = "\xD0\xB7\xD0\xB0\xD0\xBB-\xCE\xB4-\xE6\xA7\x98";
  const std::string state = dir.path().string() + "/" + name;
#if defined(_WIN32)
  const std::filesystem::path expected = dir.path() / std::u8string(name.begin(), name.end());
#else
  const std::filesystem::path expected = dir.path() / name;
#endif
  const Outcome opened = run(PFF_HOST, {"--dir", state, "try-open"});
  PFF_CHECK_MSG(contains(opened.text, "OPEN ok"), opened.text);
  PFF_CHECK(std::filesystem::exists(expected / "fabric.journal"));
  {
    Daemon daemon;
    PFF_CHECK(daemon.start(state));
  }
  const Outcome inspected = run(PFF_CTL, {"inspect", "--dir", state});
  PFF_CHECK_MSG(inspected.code == 0, inspected.text);
  PFF_CHECK_MSG(contains(inspected.text, "restarts=2"), inspected.text);
}

PFF_TEST(tools, session_of_the_readme_runs_command_by_command) {
  TempDir dir("readme");
  const std::filesystem::path home = std::filesystem::current_path();
  std::filesystem::current_path(dir.path());
  Daemon daemon;
  const bool started = daemon.start("./state");
  Outcome status;
  Outcome shutdown;
  Outcome inspect;
  if (started) {
    status = control(daemon.port, {"status"});
    shutdown = control(daemon.port, {"shutdown"});
    static_cast<void>(daemon.process.wait());
    inspect = run(PFF_CTL, {"inspect", "--dir", "./state"});
  }
  std::filesystem::current_path(home);
  PFF_CHECK(started);
  PFF_CHECK_MSG(status.code == 0 && contains(status.text, "policy_installed=0"), status.text);
  PFF_CHECK_MSG(shutdown.code == 0 && contains(shutdown.text, "stopping"), shutdown.text);
  PFF_CHECK_EQ(daemon.process.exit_code(), 0);
  PFF_CHECK_MSG(inspect.code == 0 && contains(inspect.text, "epoch=1"), inspect.text);
}

#if defined(PFF_QUICKSTART)
PFF_TEST(tools, quickstart_runs_beside_another_one_and_leaves_nothing_behind) {
  TempDir dir("quickstart");
  const std::filesystem::path other = dir.file("pff-quickstart-state");
  {
    // Another run is under way and owns the directory every run used to share.
    FabricOptions options;
    options.directory = other;
    auto running = Fabric::open(options);
    PFF_REQUIRE(running.ok());
    const TemporaryRoot root(dir.path().string());
    const Outcome outcome = run(PFF_QUICKSTART, {});
    PFF_CHECK_MSG(outcome.code == 0, outcome.text);
    PFF_CHECK_MSG(contains(outcome.text, "7. after fencing"), outcome.text);
    PFF_CHECK_MSG(contains(outcome.text, "record_effect: ok"), outcome.text);
    PFF_CHECK(std::filesystem::exists(other / "fabric.journal"));
  }
  std::error_code ec;
  std::size_t left = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir.path(), ec)) {
    left += entry.path() == other ? 0u : 1u;
  }
  PFF_CHECK_EQ(left, std::size_t{0});
}
#endif

#endif  // PFF_CTL

PFF_TEST_MAIN()
