// pffctl - Path Failover Fabric command line client and offline inspector.
//
// Exit codes: 0 done, 2 wrong command line, 3 no connection or no state
// directory, 4 the request failed, 5 the promotion was refused and nothing was
// granted, 6 the answer could not be written.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <exception>
#include <string>
#include <vector>

#include "args.hpp"
#include "pff/fabric.hpp"
#include "pff/protocol.hpp"
#include "pff/server.hpp"
#include "pff/store.hpp"

namespace {

using namespace pff;

void print_decision(const PromotionDecision& decision) {
  std::printf("outcome=%s\n", to_string(decision.outcome));
  std::printf("authority_kind=%s\n", to_string(decision.authority_kind));
  std::printf("reason=%s\n", to_string(decision.reason));
  std::printf("incumbent=%s\n", id_hex(decision.incumbent).c_str());
  std::printf("selected=%s\n",
              decision.selected.valid() ? id_hex(decision.selected).c_str() : "none");
  std::printf("examined=%zu/%zu search_limited=%d set_complete=%d\n", decision.examined,
              decision.supplied, decision.search_limited ? 1 : 0, decision.set_complete ? 1 : 0);
  std::printf("digest=%016llx\n",
              static_cast<unsigned long long>(decision_digest(decision)));
  for (const CandidateAssessment& assessment : decision.ranked) {
    std::printf("candidate path=%s rank=%u score=%lld verdict=%s reason=%s authority=%s\n",
                id_hex(assessment.path).c_str(), assessment.upstream_rank,
                static_cast<long long>(assessment.terms.total),
                to_string(assessment.verdict), to_string(assessment.reason),
                to_string(assessment.authority));
  }
}

int inspect_offline(const std::filesystem::path& directory) {
  StoreOptions options;
  options.directory = directory;
  options.inspection_only = true;
  options.create_directory = false;
  auto store = Store::open(options);
  if (!store.ok()) {
    std::fprintf(stderr, "inspect: %s\n", store.status().describe().c_str());
    return 3;
  }
  auto state = store.value()->load();
  if (!state.ok()) {
    std::fprintf(stderr, "inspect: %s\n", state.status().describe().c_str());
    return 4;
  }
  const DurableState& loaded = state.value();
  const RecoveryReport& recovery = store.value()->recovery();
  if (recovery.journal_absent && !recovery.snapshot_loaded) {
    std::fprintf(stderr, "inspect: the directory holds no durable state\n");
    return 3;
  }
  std::printf("epoch=%llu boot=%s topology=%llu path_authority=%llu policy=%llu obligations=%llu\n",
              static_cast<unsigned long long>(loaded.authority.epoch.value()),
              id_hex(loaded.authority.boot).c_str(),
              static_cast<unsigned long long>(loaded.authority.topology.value()),
              static_cast<unsigned long long>(loaded.authority.path_authority.value()),
              static_cast<unsigned long long>(loaded.authority.policy.value()),
              static_cast<unsigned long long>(loaded.authority.obligations.value()));
  std::printf("restarts=%llu last_sequence=%llu policy=%d obligations=%d sets=%zu fences=%zu\n",
              static_cast<unsigned long long>(loaded.restart_count),
              static_cast<unsigned long long>(loaded.last_sequence), loaded.has_policy ? 1 : 0,
              loaded.has_obligations ? 1 : 0, loaded.sets.size(), loaded.fences.size());
  std::printf("snapshot_loaded=%d snapshot_sequence=%llu replayed=%zu skipped=%zu torn=%d\n",
              recovery.snapshot_loaded ? 1 : 0,
              static_cast<unsigned long long>(recovery.snapshot_sequence),
              recovery.records_replayed, recovery.records_skipped,
              recovery.torn_tail_present ? 1 : 0);
  for (const AttemptRecord& attempt : loaded.attempts) {
    std::printf("attempt id=%llu state=%s reason=%s selected=%s epoch=%llu\n",
                static_cast<unsigned long long>(attempt.id.value()), to_string(attempt.state),
                to_string(attempt.terminal_reason), id_hex(attempt.selected).c_str(),
                static_cast<unsigned long long>(attempt.epoch.value()));
  }
  for (const LineageEntry& entry : loaded.lineage) {
    std::printf("lineage seq=%llu outcome=%s attempt=%llu selected=%s reason=%s\n",
                static_cast<unsigned long long>(entry.sequence), to_string(entry.outcome),
                static_cast<unsigned long long>(entry.attempt.value()),
                id_hex(entry.selected).c_str(), to_string(entry.reason));
  }
  return 0;
}

}  // namespace

int run_command(int argc, char** argv) {
  using namespace pff::tools;

  const auto cmd = command(argc, argv);
  Accepted accepted;
  accepted.words = 1;
  accepted.optional = {"--host", "--nonce"};
  std::string problem;
  if (!cmd.has_value()) {
    problem = "a command is required";
  } else if (*cmd == "inspect") {
    accepted.required = {"--dir"};
    accepted.optional.emplace_back("--port");
  } else if (*cmd == "status" || *cmd == "shutdown") {
    accepted.required = {"--port"};
  } else if (*cmd == "lineage") {
    accepted.required = {"--port"};
    accepted.optional.emplace_back("--limit");
  } else if (*cmd == "evaluate" || *cmd == "promote") {
    accepted.required = {"--port", "--incumbent", "--set"};
  } else if (*cmd == "fence") {
    accepted.required = {"--port", "--path"};
  } else {
    problem = "unknown command " + *cmd;
  }
  if (problem.empty()) {
    problem = check_arguments(argc, argv, accepted);
  }
  const std::uint64_t port = arg_u64(argc, argv, "--port", 0, 1, UINT16_MAX, problem);
  const std::uint64_t nonce = arg_u64(argc, argv, "--nonce", 0, 0, UINT64_MAX, problem);
  const std::uint64_t limit = arg_u64(argc, argv, "--limit", 32, 0, UINT64_MAX, problem);
  // Zero is the absent identity and never names a path or a set.
  const std::uint64_t incumbent = arg_u64(argc, argv, "--incumbent", 0, 1, UINT64_MAX, problem);
  const std::uint64_t set = arg_u64(argc, argv, "--set", 0, 1, UINT64_MAX, problem);
  const std::uint64_t fenced = arg_u64(argc, argv, "--path", 0, 1, UINT64_MAX, problem);
  if (!problem.empty()) {
    std::fprintf(stderr,
                 "pffctl: %s\n"
                 "usage: pffctl [--host H] [--port N] <command> [args]\n"
                 "  status\n"
                 "  lineage [--limit N]\n"
                 "  evaluate --incumbent I --set S\n"
                 "  promote  --incumbent I --set S\n"
                 "  fence    --path P\n"
                 "  shutdown\n"
                 "  inspect  --dir D   (offline, read-only)\n",
                 problem.c_str());
    return 2;
  }

  if (*cmd == "inspect") {
    return inspect_offline(to_path(*arg_value(argc, argv, "--dir")));
  }

  ClientOptions options;
  options.host = arg_or(argc, argv, "--host", "127.0.0.1");
  options.port = static_cast<std::uint16_t>(port);
  options.name = "pffctl";
  options.nonce = nonce;

  auto client = Client::connect(options);
  if (!client.ok()) {
    std::fprintf(stderr, "pffctl: %s\n", client.status().describe().c_str());
    return 3;
  }

  const HelloResponse& hello = client.value()->hello();
  std::printf("session=%s epoch=%llu boot=%s incarnation=%s\n",
              id_hex(hello.session).c_str(),
              static_cast<unsigned long long>(hello.epoch.value()), id_hex(hello.boot).c_str(),
              id_hex(hello.incarnation).c_str());

  if (*cmd == "status") {
    auto status = client.value()->status();
    if (!status.ok()) {
      std::fprintf(stderr, "status: %s\n", status.status().describe().c_str());
      return 4;
    }
    std::printf("policy_installed=%d obligations_installed=%d sets=%llu active_attempts=%llu\n",
                status.value().policy_installed ? 1 : 0,
                status.value().obligations_installed ? 1 : 0,
                static_cast<unsigned long long>(status.value().alternate_sets),
                static_cast<unsigned long long>(status.value().active_attempts));
    std::printf("authorized=%llu committed=%llu refused=%llu indeterminate=%llu fences=%llu\n",
                static_cast<unsigned long long>(status.value().stats.promotions_authorized),
                static_cast<unsigned long long>(status.value().stats.promotions_committed),
                static_cast<unsigned long long>(status.value().stats.promotions_refused),
                static_cast<unsigned long long>(status.value().stats.promotions_indeterminate),
                static_cast<unsigned long long>(status.value().stats.fences_recorded));
    return 0;
  }
  if (*cmd == "lineage") {
    auto lineage = client.value()->lineage(static_cast<std::size_t>(limit));
    if (!lineage.ok()) {
      std::fprintf(stderr, "lineage: %s\n", lineage.status().describe().c_str());
      return 4;
    }
    for (const LineageEntry& entry : lineage.value().entries) {
      std::printf("seq=%llu outcome=%s attempt=%llu incumbent=%s selected=%s reason=%s\n",
                  static_cast<unsigned long long>(entry.sequence), to_string(entry.outcome),
                  static_cast<unsigned long long>(entry.attempt.value()),
                  id_hex(entry.incumbent).c_str(), id_hex(entry.selected).c_str(),
                  to_string(entry.reason));
    }
    std::printf("entries=%zu truncated=%d\n", lineage.value().entries.size(),
                lineage.value().truncated ? 1 : 0);
    return 0;
  }
  if (*cmd == "shutdown") {
    const Status status = client.value()->shutdown();
    if (!status.ok()) {
      std::fprintf(stderr, "shutdown: %s\n", status.describe().c_str());
      return 4;
    }
    std::printf("stopping\n");
    return 0;
  }

  PromotionRequest request;
  request.incumbent = PathId::from_value(incumbent);
  request.set = AlternateSetId::from_value(set);
  request.condition = IncumbentCondition::failed;
  const AuthorityVector authority = client.value()->hello().authority;
  request.policy_generation = authority.policy;
  request.obligations_generation = authority.obligations;
  request.topology_generation = authority.topology;
  request.path_authority_generation = authority.path_authority;
  request.epoch = authority.epoch;
  request.boot = authority.boot;

  if (*cmd == "evaluate" || *cmd == "promote") {
    if (*cmd == "evaluate") {
      auto decision = client.value()->evaluate(request);
      if (!decision.ok()) {
        std::fprintf(stderr, "evaluate: %s\n", decision.status().describe().c_str());
        return 4;
      }
      print_decision(decision.value());
      return 0;
    }
    auto response = client.value()->promote(request);
    if (!response.ok()) {
      std::fprintf(stderr, "promote: %s\n", response.status().describe().c_str());
      return 4;
    }
    print_decision(response.value().decision);
    std::printf("grant=%s attempt=%llu\n", id_hex(response.value().grant).c_str(),
                static_cast<unsigned long long>(response.value().attempt.value()));
    // A refusal is a full answer, but it is not a promotion.
    return response.value().grant.valid() ? 0 : 5;
  }
  if (*cmd == "fence") {
    const PathId path = PathId::from_value(fenced);
    const Status status = client.value()->fence_path(path, Reason::path_fenced);
    if (!status.ok()) {
      std::fprintf(stderr, "fence: %s\n", status.describe().c_str());
      return 4;
    }
    std::printf("fenced=%s\n", id_hex(path).c_str());
    return 0;
  }

  std::fprintf(stderr, "pffctl: unknown command %s\n", cmd->c_str());
  return 2;
}

int run_main(int argc, char** argv) {
  const int code = run_command(argc, argv);
  if ((code == 0 || code == 5) && !pff::tools::output_written()) {
    std::fprintf(stderr, "pffctl: cannot write to standard output\n");
    return 6;
  }
  return code;
}
int main(int argc, char** argv) {
  try {
    pff::tools::Arguments arguments(argc, argv);
    return run_main(arguments.count(), arguments.values());
  } catch (const std::exception& error) {
    std::fprintf(stderr, "pffctl: fatal: %s\n", error.what());
    return 70;
  } catch (...) {
    std::fprintf(stderr, "pffctl: fatal: unknown error\n");
    return 70;
  }
}

