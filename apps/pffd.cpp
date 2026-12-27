// pffd - Path Failover Fabric coordinator daemon.
//
// Opens the durable state directory, advances the incarnation boundary and
// serves the framed protocol on a loopback socket. The bound port is printed on
// stdout as a single line so that supervisors and tests can discover it without
// guessing or polling.
//
// Exit codes: 0 stopped on request, 2 wrong command line, 3 state directory not
// opened, 4 port not available, 5 service failed, 6 port could not be announced.
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <utility>

#include "args.hpp"
#include "pff/crc32c.hpp"
#include "pff/fabric.hpp"
#include "pff/server.hpp"

int run_main(int argc, char** argv) {
  using namespace pff;
  using namespace pff::tools;

  Accepted accepted;
  accepted.required = {"--dir"};
  accepted.optional = {"--port", "--bind", "--provenance"};
  accepted.flags = {"--no-shutdown"};
  std::string problem = check_arguments(argc, argv, accepted);
  const std::uint64_t port = arg_u64(argc, argv, "--port", 0, 0, UINT16_MAX, problem);
  const std::string bind_address = arg_or(argc, argv, "--bind", "127.0.0.1");
  if (problem.empty() && bind_address.rfind("127.", 0) != 0) {
    problem = "the service listens on a loopback address only, not on \"" + bind_address + "\"";
  }
  const std::string provenance = arg_or(argc, argv, "--provenance", "synthetic");
  if (problem.empty() && provenance != "real" && provenance != "synthetic") {
    problem = "option --provenance needs real or synthetic, not \"" + provenance + "\"";
  }
  if (!problem.empty()) {
    std::fprintf(stderr,
                 "pffd: %s\n"
                 "usage: pffd --dir <state-dir> [--port N] [--bind 127.0.0.1] "
                 "[--no-shutdown] [--provenance real|synthetic]\n",
                 problem.c_str());
    return 2;
  }

  ServerOptions server_options;
  server_options.bind_address = bind_address;
  server_options.port = static_cast<std::uint16_t>(port);
  server_options.allow_shutdown = !flag_present(argc, argv, "--no-shutdown");

  // Declared before the server, whose session threads use it until they end.
  std::unique_ptr<Fabric> fabric;

  // The port first: opening the state directory starts a new incarnation and
  // fences what was in flight, which a daemon that cannot serve must not do.
  auto server = Server::bind(server_options);
  if (!server.ok()) {
    std::fprintf(stderr, "pffd: cannot start service: %s\n", server.status().describe().c_str());
    return 4;
  }

  FabricOptions fabric_options;
  fabric_options.directory = to_path(*arg_value(argc, argv, "--dir"));
  fabric_options.provenance = provenance == "real" ? Provenance::real : Provenance::synthetic;

  auto opened = Fabric::open(fabric_options);
  if (!opened.ok()) {
    std::fprintf(stderr, "pffd: cannot open state directory: %s\n",
                 opened.status().describe().c_str());
    return 3;
  }
  fabric = std::move(opened).value();
  server.value()->attach(*fabric);

  const FabricIdentity identity = fabric->identity();
  std::printf("LISTENING %u\n", static_cast<unsigned>(server.value()->port()));
  std::printf("IDENTITY epoch=%llu boot=%s incarnation=%s restart=%llu\n",
              static_cast<unsigned long long>(identity.epoch.value()),
              id_hex(identity.boot).c_str(), id_hex(identity.incarnation).c_str(),
              static_cast<unsigned long long>(identity.restart_count));
  if (!output_written()) {
    // Nobody can learn the port, so nobody could reach or stop this service.
    std::fprintf(stderr, "pffd: cannot write the port to standard output\n");
    return 6;
  }

  const Status status = server.value()->run();
  if (!status.ok()) {
    std::fprintf(stderr, "pffd: service stopped with error: %s\n", status.describe().c_str());
    return 5;
  }
  std::printf("STOPPED\n");
  std::fflush(stdout);
  return 0;
}
int main(int argc, char** argv) {
  try {
    pff::tools::Arguments arguments(argc, argv);
    return run_main(arguments.count(), arguments.values());
  } catch (const std::exception& error) {
    std::fprintf(stderr, "pffd: fatal: %s\n", error.what());
    return 70;
  } catch (...) {
    std::fprintf(stderr, "pffd: fatal: unknown error\n");
    return 70;
  }
}

