#pragma once
// The way to another machine: two streams of one QUIC connection
// (idl/forge_game.npidl), one of which arrives whole and one as datagrams.
//
// A server makes itself a certificate, and writes an invitation: a file that
// says where it is and holds that certificate. Whoever has the file can come
// in, and knows that it is this server.
#include <filesystem>
#include <memory>
#include <string>

#include "forge/net/link.hpp"

namespace nprpc {
class Rpc;
}

namespace forge::net {

class QuicServer {
 public:
  struct Options {
    /// By which name or address the others reach this machine.
    std::string host = "localhost";
    uint16_t port = 4950;
    /// Where its key and certificate are, or are made.
    std::filesystem::path keys;
    std::filesystem::path invitation = {};
    size_t most = 64;
  };
  /// The runtime of the process, of which there is only one, is made here.
  static std::unique_ptr<QuicServer> open(const Options& options, std::string& error);
  ~QuicServer();
  /// Somebody who came since. They have not said anything yet.
  std::unique_ptr<Link> next();
  nprpc::Rpc& rpc();

 private:
  struct Door;
  explicit QuicServer(std::unique_ptr<Door> door);
  std::unique_ptr<Door> door_;
};

/// Goes to a server, which takes a moment or `seconds`, and throws a
/// std::runtime_error when there is none. Links have to be gone before `rpc`.
std::unique_ptr<Link> join(nprpc::Rpc& rpc, const std::filesystem::path& invitation, double seconds = 5);

}  // namespace forge::net
