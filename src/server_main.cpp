// rex_server --id N --nodes host:port,host:port,host:port --dir PATH [--fsync 0|1] [--tick-ms N] [--spin-us N]
#include <csignal>
#include <cstdio>
#include <exception>

#include "rex/args.hpp"
#include "rex/server.hpp"

namespace {
rex::Server* g_server = nullptr;
void on_signal(int) {
  if (g_server) g_server->stop();
}
}  // namespace

int main(int argc, char** argv) try {
  const rex::Args a(argc, argv);
  rex::ServerConfig c;
  c.id = static_cast<rex::raft::NodeId>(a.u64("--id", 0));
  c.nodes = rex::parse_endpoints(a.str("--nodes"));
  c.data_dir = a.str("--dir");
  c.durable = a.u64("--fsync", 1) != 0;
  c.tick_ms = static_cast<std::uint32_t>(a.u64("--tick-ms", 10));
  c.spin_us = static_cast<std::uint32_t>(a.u64("--spin-us", 0));
  if (c.id == 0 || c.id > c.nodes.size() || c.data_dir.empty()) {
    std::fprintf(stderr, "usage: %s --id N --nodes host:port,host:port,host:port --dir PATH\n", argv[0]);
    return 2;
  }
  auto& x = c.replica.exchange;
  x.engine.max_symbols = static_cast<std::uint32_t>(a.u64("--symbols", 64));
  x.engine.max_orders = static_cast<std::uint32_t>(a.u64("--max-orders", 1 << 18));
  x.engine.max_levels_per_side = static_cast<std::uint32_t>(a.u64("--max-levels", 1 << 12));
  x.session_window = static_cast<std::uint32_t>(a.u64("--session-window", 1024));
  c.replica.snapshot_every = a.u64("--snapshot-every", 100000);
  c.replica.snapshot_retain = a.u64("--snapshot-retain", 10000);
  rex::Server server(c);
  g_server = &server;
  std::signal(SIGTERM, on_signal);
  std::signal(SIGINT, on_signal);
  server.run();
  g_server = nullptr;
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "rex_server: %s\n", e.what());
  return 1;
}
