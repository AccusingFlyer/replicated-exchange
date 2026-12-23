// Starts, kills and restarts three real rex_server processes on this machine.
#pragma once
#include <sys/prctl.h>
#include <sys/wait.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "rex/client.hpp"

namespace rex {

class LocalCluster {
 public:
  LocalCluster(std::string server, std::string dir, std::vector<std::string> extra)
      : server_(std::move(server)), dir_(std::move(dir)), extra_(std::move(extra)) {
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    std::vector<int> fds;
    for (int i = 0; i < 3; ++i) {  // let the kernel pick free ports
      const int fd = start_listen(Endpoint{"127.0.0.1", 0});
      sockaddr_in a{};
      socklen_t len = sizeof a;
      ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len);
      nodes_.push_back(Endpoint{"127.0.0.1", ntohs(a.sin_port)});
      fds.push_back(fd);
    }
    for (int fd : fds) ::close(fd);
    for (std::uint32_t id = 1; id <= 3; ++id) start(id);
  }
  ~LocalCluster() {
    for (std::uint32_t id = 1; id <= 3; ++id) stop(id, SIGKILL);
  }
  LocalCluster(const LocalCluster&) = delete;
  LocalCluster& operator=(const LocalCluster&) = delete;

  const std::vector<Endpoint>& nodes() const { return nodes_; }

  void start(std::uint32_t id) {
    std::string list;
    for (const auto& n : nodes_) list += (list.empty() ? "" : ",") + n.host + ":" + std::to_string(n.port);
    std::vector<std::string> args = {server_, "--id", std::to_string(id), "--nodes", list, "--dir", dir_ + "/n" + std::to_string(id)};
    args.insert(args.end(), extra_.begin(), extra_.end());
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) throw_errno("fork");
    if (pid == 0) {
      ::prctl(PR_SET_PDEATHSIG, SIGKILL);
      ::execv(argv[0], argv.data());
      std::perror("exec server");
      ::_exit(127);
    }
    pids_[id] = pid;
  }

  // Returns the exit status, or -1 if the node was not running.
  int stop(std::uint32_t id, int sig) {
    if (pids_[id] <= 0) return -1;
    ::kill(pids_[id], sig);
    int status = 0;
    ::waitpid(pids_[id], &status, 0);
    pids_[id] = 0;
    return status;
  }

  // The node that leads the highest term right now, 0 if none does.
  std::uint32_t leader() const {
    std::uint32_t id = 0;
    std::uint64_t term = 0;
    for (std::uint32_t i = 1; i <= 3; ++i) {
      NodeStats s;
      if (query_stats(nodes_[i - 1], s) && s.role == 3 && s.term > term) {
        id = i;
        term = s.term;
      }
    }
    return id;
  }

  // Waits until all nodes report the same applied index and commit index, then returns their statistics.
  std::vector<NodeStats> converged(int timeout_ms = 20000) const {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      std::vector<NodeStats> v(3);
      bool ok = true;
      for (std::size_t i = 0; i < 3; ++i) ok = ok && query_stats(nodes_[i], v[i]);
      if (ok && v[0].applied == v[1].applied && v[1].applied == v[2].applied && v[0].applied > 0 &&
          std::any_of(v.begin(), v.end(), [](const NodeStats& s) { return s.role == 3 && s.commit == s.applied; }))
        return v;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return {};
  }

 private:
  std::string server_, dir_;
  std::vector<std::string> extra_;
  std::vector<Endpoint> nodes_;
  pid_t pids_[4] = {};
};

}  // namespace rex
