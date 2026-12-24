#ifndef __NPRPC_FORGE_GAME_HPP__
#define __NPRPC_FORGE_GAME_HPP__

#include <cstring>
#include <variant>
#include <nprpc/flat.hpp>
#include <nprpc/nprpc.hpp>
#include <nprpc/bidi_stream.hpp>
#include <nprpc/stream_writer.hpp>
#include <nprpc/stream_reader.hpp>

// Module export macro
#ifdef NPRPC_EXPORTS
#  define FORGE_GAME_API NPRPC_EXPORT_ATTR
#else
#  define FORGE_GAME_API NPRPC_IMPORT_ATTR
#endif

namespace lava::forge::game {

class FORGE_GAME_API IGameServer_Servant
  : public virtual ::nprpc::ObjectServant
{
public:
  static std::string_view _get_class() noexcept { return "forge_game/lava.forge.game.GameServer#d48e0be2c83b6450"; }
  std::string_view get_class() const noexcept override { return IGameServer_Servant::_get_class(); }
  void dispatch(::nprpc::SessionContext& ctx, [[maybe_unused]] bool from_parent) override;
  /// Everything arrives, in the order it was sent in.
  virtual ::nprpc::Task<> Play (uint64_t ticket, ::nprpc::BidiStream<std::vector<uint8_t>, std::vector<uint8_t>> stream) = 0;
  /// The newest state, as datagrams: they may be lost, or be late.
  virtual ::nprpc::Task<> Fresh (uint64_t ticket, ::nprpc::BidiStream<std::vector<uint8_t>, std::vector<uint8_t>> stream) = 0;
};

class FORGE_GAME_API GameServer
  : public virtual ::nprpc::Object
{
  const uint8_t interface_idx_;
public:
  using servant_t = IGameServer_Servant;

  GameServer(uint8_t interface_idx) : interface_idx_(interface_idx) {}
  /// Everything arrives, in the order it was sent in.
  std::pair<::nprpc::StreamWriter<std::vector<uint8_t>>, ::nprpc::StreamReader<std::vector<uint8_t>>> Play (uint64_t ticket);
  /// The newest state, as datagrams: they may be lost, or be late.
  std::pair<::nprpc::StreamWriter<std::vector<uint8_t>>, ::nprpc::StreamReader<std::vector<uint8_t>>> Fresh (uint64_t ticket);
};

} // module lava::forge::game
namespace nprpc::detail::stream_codec {
template<>
inline std::vector<uint8_t> deserialize<std::vector<uint8_t>>(::nprpc::flat_buffer& buf) {
  ::nprpc::impl::flat::StreamChunk_Direct __chunk(buf, sizeof(::nprpc::impl::Header));
  auto __span = __chunk.data();
  ::nprpc::flat_buffer __elem_buf;
  auto __mb = __elem_buf.prepare(__span.size());
  std::memcpy(__mb.data(), __span.data(), __span.size());
  __elem_buf.commit(__span.size());
  std::vector<uint8_t> __result;
  ::nprpc::flat::Vector_Direct1<uint8_t> __d(__elem_buf, 0);
  {
    auto span = __d();
    __result.resize(span.size());
    memcpy(__result.data(), span.data(), 1 * span.size());
  }
  return __result;
}
} // namespace nprpc::detail::stream_codec

namespace nprpc::detail::stream_codec {
template<>
inline ::nprpc::flat_buffer serialize<std::vector<uint8_t>>(const std::vector<uint8_t>& value) {
  ::nprpc::flat_buffer __buf;
  __buf.prepare(8 + 128);
  __buf.commit(8);
  ::nprpc::flat::Vector_Direct1<uint8_t> __d(__buf, 0);
  __d.length(static_cast<uint32_t>(value.size()));
  memcpy(__d().data(), value.data(), value.size() * 1);
  return __buf;
}
} // namespace nprpc::detail::stream_codec


#endif