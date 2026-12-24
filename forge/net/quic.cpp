#include "forge/net/quic.hpp"

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <nprpc/nprpc.hpp>
#include <random>
#include <stdexcept>
#include <thread>

#include "gen/forge_game.hpp"

extern char** environ;

namespace forge::net {

namespace idl = lava::forge::game;

namespace {

using Reader_ = nprpc::StreamReader<Bytes>;
using Writer_ = nprpc::StreamWriter<Bytes>;
using Stream = nprpc::BidiStream<Bytes, Bytes>;

/// The name on every server's certificate: which server it is, the
/// certificate itself says.
constexpr const char* kName = "lavaforge-server";
/// Unread, of either way: a program that says so much and more is not heard
/// out, and packets that are so old are nothing new.
constexpr size_t kMostUnread = 8 << 20, kMostPackets = 256;

/// One stream between the network's threads, which write into it, and the
/// one that plays.
struct Way {
  std::mutex mutex;
  Writer_* writer = nullptr;
  std::deque<Bytes> came;
  size_t unread = 0;
  bool datagrams = false, over = false;

  bool send(const Bytes& message) {
    std::lock_guard lock(mutex);
    return writer && writer->write(message);
  }
  bool take(Bytes message) {
    std::lock_guard lock(mutex);
    if (over) return false;
    unread += message.size();
    came.push_back(std::move(message));
    if (datagrams) {
      if (came.size() > kMostPackets) unread -= came.front().size(), came.pop_front();
    } else if (unread > kMostUnread) {
      over = true;
    }
    return !over;
  }
  std::optional<Bytes> next() {
    std::lock_guard lock(mutex);
    if (came.empty()) return std::nullopt;
    Bytes message = std::move(came.front());
    came.pop_front();
    unread -= message.size();
    return message;
  }
  /// The writer goes: nothing is written any more.
  void finish() {
    std::lock_guard lock(mutex);
    if (writer) std::exchange(writer, nullptr)->close();
    over = true;
  }
  bool done() {
    std::lock_guard lock(mutex);
    return over;
  }
};
using Ways = std::array<std::shared_ptr<Way>, 2>;  // the sure one, and the fresh one

class QuicLink : public Link {
 public:
  explicit QuicLink(Ways ways) : ways_(std::move(ways)) {}
  ~QuicLink() override {
    for (const auto& way : ways_) way->finish();
  }
  bool sure(Bytes message) override { return !closed() && ways_[0]->send(message); }
  void fresh(Bytes packet) override { ways_[1]->send(packet); }
  std::optional<Bytes> nextSure() override { return ways_[0]->next(); }
  std::optional<Bytes> nextFresh() override { return ways_[1]->next(); }
  bool closed() const override { return ways_[0]->done() || ways_[1]->done(); }

 private:
  Ways ways_;
};

/// A client's end of one stream. Reading waits, so it has a thread.
class Reading {
 public:
  Reading(std::pair<Writer_, Reader_> stream, bool datagrams) : writer_(std::move(stream.first)), reader_(std::move(stream.second)) {
    way->datagrams = datagrams;
    way->writer = &writer_;
    thread_ = std::thread([this] {
      try {
        while (auto message = reader_.read_next())
          if (!way->take(std::move(*message))) break;
      } catch (const std::exception&) {
        // The connection is lost.
      }
      way->finish();
    });
  }
  ~Reading() {
    way->finish();
    reader_.on_complete();  // or it would wait for the server to say so
    thread_.join();
  }
  const std::shared_ptr<Way> way = std::make_shared<Way>();

 private:
  Writer_ writer_;
  Reader_ reader_;
  std::thread thread_;
};

class Joined : public QuicLink {
 public:
  Joined(nprpc::ObjectPtr<idl::GameServer> server, std::unique_ptr<Reading> sure, std::unique_ptr<Reading> fresh)
      : QuicLink({sure->way, fresh->way}), server_(std::move(server)), sure_(std::move(sure)), fresh_(std::move(fresh)) {}

 private:
  nprpc::ObjectPtr<idl::GameServer> server_;
  std::unique_ptr<Reading> sure_, fresh_;
};

uint64_t dice() {
  std::random_device device;
  return uint64_t(device()) << 32 | device();
}

bool run(std::vector<std::string> command) {
  std::vector<char*> args;
  for (std::string& a : command) args.push_back(a.data());
  args.push_back(nullptr);
  posix_spawn_file_actions_t quiet;
  posix_spawn_file_actions_init(&quiet);
  posix_spawn_file_actions_addopen(&quiet, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  pid_t child = 0;
  const bool began = posix_spawnp(&child, args[0], &quiet, nullptr, args.data(), environ) == 0;
  posix_spawn_file_actions_destroy(&quiet);
  int status = 0;
  return began && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::string text(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

}  // namespace

// MARK: Letting others in

struct QuicServer::Door final : idl::IGameServer_Servant {
  nprpc::Rpc* rpc = nullptr;
  std::filesystem::path invitation;
  size_t most = 64;
  std::mutex mutex;
  /// Of whom one stream is there and the other is not yet.
  std::map<std::pair<nprpc::SessionContext*, uint64_t>, Ways> half;
  std::deque<Ways> came;

  std::shared_ptr<Way> seat(uint64_t ticket, size_t which) {
    std::lock_guard lock(mutex);
    std::erase_if(half, [](const auto& h) {
      return std::ranges::any_of(h.second, [](const auto& way) { return way && way->done(); });
    });
    if (half.size() + came.size() >= most) return nullptr;
    const auto key = std::pair(&nprpc::get_context(), ticket);
    Ways& ways = half[key];
    if (ways[which]) return nullptr;
    const auto way = ways[which] = std::make_shared<Way>();
    way->datagrams = which == 1;
    return way;
  }
  void sit() {
    std::lock_guard lock(mutex);
    std::erase_if(half, [this](const auto& h) {
      const bool both = h.second[0] && h.second[1] && ready(*h.second[0]) && ready(*h.second[1]);
      if (both) came.push_back(h.second);
      return both;
    });
  }
  static bool ready(Way& way) {
    std::lock_guard lock(way.mutex);
    return way.writer;
  }

  nprpc::Task<> carry(std::shared_ptr<Way> way, Stream stream) {
    if (way) {
      {
        std::lock_guard lock(way->mutex);
        way->writer = &stream.writer;
      }
      sit();
      try {
        while (auto message = co_await stream.reader)
          if (!way->take(std::move(*message))) break;
      } catch (const std::exception&) {
        // They are gone.
      }
      way->finish();
    } else {
      stream.writer.close();
    }
  }
  nprpc::Task<> Play(uint64_t ticket, Stream stream) override { return carry(seat(ticket, 0), std::move(stream)); }
  nprpc::Task<> Fresh(uint64_t ticket, Stream stream) override { return carry(seat(ticket, 1), std::move(stream)); }
};

QuicServer::QuicServer(std::unique_ptr<Door> door) : door_(std::move(door)) {}
QuicServer::~QuicServer() {
  std::error_code ignored;
  std::filesystem::remove(door_->invitation, ignored);
  // Everybody is told as their connection ends.
  door_->rpc->destroy();
}
nprpc::Rpc& QuicServer::rpc() { return *door_->rpc; }

std::unique_ptr<Link> QuicServer::next() {
  std::lock_guard lock(door_->mutex);
  if (door_->came.empty()) return nullptr;
  auto link = std::make_unique<QuicLink>(std::move(door_->came.front()));
  door_->came.pop_front();
  return link;
}

std::unique_ptr<QuicServer> QuicServer::open(const Options& options, std::string& error) {
  const auto key = options.keys / "server.key", certificate = options.keys / "server.crt";
  try {
    std::filesystem::create_directories(options.keys);
    if (!std::filesystem::exists(key) || !std::filesystem::exists(certificate)) {
      const mode_t before = umask(077);
      const bool made = run({"openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-sha256", "-days", "3650", "-nodes",
                             "-keyout", key.string(), "-out", certificate.string(), "-subj", std::string("/CN=") + kName, "-addext",
                             std::string("subjectAltName=DNS:") + kName});
      umask(before);
      if (!made) throw std::runtime_error("openssl could not make a certificate in " + options.keys.string());
    }
    auto door = std::make_unique<Door>();
    door->most = options.most, door->invitation = options.invitation;
    door->rpc = nprpc::RpcBuilder()
                    .set_log_level(nprpc::LogLevel::error)
                    .with_hostname(options.host)
                    .with_quic(options.port)
                    .quic_connection_limits(4 * options.most, options.most, 32)
                    .ssl(certificate.string(), key.string())
                    .build();
    door->rpc->start_thread_pool(2);
    nprpc::Poa* poa = door->rpc->create_poa().with_max_objects(1).with_lifespan(nprpc::PoaPolicy::Lifespan::Persistent).build();
    const nprpc::ObjectId self = poa->activate_object(door.get(), nprpc::ObjectActivationFlags::quic);

    if (options.invitation.has_parent_path()) std::filesystem::create_directories(options.invitation.parent_path());
    const auto fresh = options.invitation.string() + ".new";
    {
      std::ofstream out(fresh, std::ios::binary);
      out << self.to_string() << "\n" << text(certificate);
      if (!out.flush()) throw std::runtime_error("the invitation could not be written to " + options.invitation.string());
    }
    std::filesystem::rename(fresh, options.invitation);
    return std::unique_ptr<QuicServer>(new QuicServer(std::move(door)));
  } catch (const std::exception& wrong) {
    error = wrong.what();
    return nullptr;
  }
}

// MARK: Going there

std::unique_ptr<Link> join(nprpc::Rpc& rpc, const std::filesystem::path& invitation, double seconds) {
  const std::string said = text(invitation);
  const size_t line = said.find('\n');
  if (line == std::string::npos || said.find("BEGIN CERTIFICATE", line) == std::string::npos)
    throw std::runtime_error(invitation.string() + " is no invitation.");
  // Only this one is believed. What is no certificate in it is passed over.
  rpc.configure_quic_client_tls({.ca_file = invitation.string(), .certificate_file = {}, .private_key_file = {}});
  rpc.configure_quic_client_server_name(kName);
  nprpc::Object* object = nprpc::Object::from_string(std::string_view(said).substr(0, line));
  if (!object) throw std::runtime_error(invitation.string() + " is no invitation.");
  nprpc::ObjectPtr<idl::GameServer> server(nprpc::narrow<idl::GameServer>(object));
  if (!server) {
    object->release();
    throw std::runtime_error("The server is of another version.");
  }
  try {
    server->set_preferred_transport(nprpc::EndPointType::Quic);
    if (!server->select_endpoint()) throw std::runtime_error("no way there");
    server->set_timeout(uint32_t(seconds * 1000));
    const uint64_t ticket = dice();
    auto sure = std::make_unique<Reading>(server->Play(ticket), false);
    auto fresh = std::make_unique<Reading>(server->Fresh(ticket), true);
    return std::make_unique<Joined>(std::move(server), std::move(sure), std::move(fresh));
  } catch (const std::exception& wrong) {
    throw std::runtime_error(std::string("The server cannot be reached: ") + wrong.what());
  }
}

}  // namespace forge::net
