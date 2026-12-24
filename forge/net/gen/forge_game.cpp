#include "forge_game.hpp"
#include <nprpc/impl/nprpc_impl.hpp>
#include <nprpc/impl/deferred_call.hpp>

void forge_game_throw_exception(::nprpc::flat_buffer& buf);

namespace lava::forge::game {

namespace {
struct forge_game_M1 {
  uint64_t _1;
};

class forge_game_M1_Direct {
  ::nprpc::flat_buffer& buffer_;
  const std::uint32_t offset_;

  auto& base() noexcept { return *reinterpret_cast<forge_game_M1*>(reinterpret_cast<std::byte*>(buffer_.data().data()) + offset_); }
  auto const& base() const noexcept { return *reinterpret_cast<const forge_game_M1*>(reinterpret_cast<const std::byte*>(buffer_.data().data()) + offset_); }
public:
  uint32_t offset() const noexcept { return offset_; }
  void* __data() noexcept { return (void*)&base(); }
  forge_game_M1_Direct(::nprpc::flat_buffer& buffer, std::uint32_t offset)
    : buffer_(buffer)
    , offset_(offset)
  {
  }
  const uint64_t& _1() const noexcept { return base()._1;}
  uint64_t& _1() noexcept { return base()._1;}
};


bool check_1Fu64(::nprpc::flat_buffer& buf, forge_game_M1_Direct& ia) {
  if (static_cast<std::uint32_t>(buf.size()) < ia.offset() + 8) goto check_failed;
  return true;
check_failed:
  return false;
}
} //

std::pair<::nprpc::StreamWriter<std::vector<uint8_t>>, ::nprpc::StreamReader<std::vector<uint8_t>>> GameServer::Play(uint64_t ticket) {
  auto session = ::nprpc::impl::g_rpc->get_session(this->get_endpoint());
  auto stream_id = ::nprpc::impl::StreamManager::generate_stream_id();
  ::nprpc::StreamWriter<std::vector<uint8_t>> writer(session->ctx(), stream_id);
  ::nprpc::StreamReader<std::vector<uint8_t>> reader(session->ctx(), stream_id, ::nprpc::impl::StreamManager::kDefaultReaderWindow);
  ::nprpc::flat_buffer buf;
  buf.prepare(56);
  buf.commit(56);
  auto* header = static_cast<::nprpc::impl::Header*>(buf.data().data());
  header->msg_id = ::nprpc::impl::MessageId::StreamInitialization;
  header->msg_type = ::nprpc::impl::MessageType::Request;
  ::nprpc::impl::flat::StreamInit_Direct init(buf, sizeof(::nprpc::impl::Header));
  init.stream_id() = stream_id;
  init.poa_idx() = this->poa_idx();
  init.interface_idx() = interface_idx_;
  init.object_id() = this->object_id();
  init.func_idx() = 0;
  init.stream_kind() = ::nprpc::impl::StreamKind::Bidi;
  init.initial_credits() = ::nprpc::impl::StreamManager::kDefaultReaderWindow;
  forge_game_M1_Direct _(buf,48);
  _._1() = ticket;
  header->size = static_cast<uint32_t>(buf.size());
  session->send_receive(buf, this->get_timeout());
  auto std_reply = ::nprpc::impl::handle_standart_reply(buf);
  if (std_reply != 0) { throw ::nprpc::Exception("Unknown Error"); }
  session->ctx().stream_manager->defer_stream_start(stream_id);
  session->ctx().stream_manager->on_reply_sent();
  return { std::move(writer), std::move(reader) };
}

std::pair<::nprpc::StreamWriter<std::vector<uint8_t>>, ::nprpc::StreamReader<std::vector<uint8_t>>> GameServer::Fresh(uint64_t ticket) {
  auto session = ::nprpc::impl::g_rpc->get_session(this->get_endpoint());
  auto stream_id = ::nprpc::impl::StreamManager::generate_stream_id(true);
  ::nprpc::StreamWriter<std::vector<uint8_t>> writer(session->ctx(), stream_id);
  ::nprpc::StreamReader<std::vector<uint8_t>> reader(session->ctx(), stream_id, ::nprpc::impl::StreamManager::kDefaultReaderWindow);
  ::nprpc::flat_buffer buf;
  buf.prepare(56);
  buf.commit(56);
  auto* header = static_cast<::nprpc::impl::Header*>(buf.data().data());
  header->msg_id = ::nprpc::impl::MessageId::StreamInitialization;
  header->msg_type = ::nprpc::impl::MessageType::Request;
  ::nprpc::impl::flat::StreamInit_Direct init(buf, sizeof(::nprpc::impl::Header));
  init.stream_id() = stream_id;
  init.poa_idx() = this->poa_idx();
  init.interface_idx() = interface_idx_;
  init.object_id() = this->object_id();
  init.func_idx() = 1;
  init.stream_kind() = ::nprpc::impl::StreamKind::Bidi;
  init.initial_credits() = ::nprpc::impl::StreamManager::kDefaultReaderWindow;
  forge_game_M1_Direct _(buf,48);
  _._1() = ticket;
  header->size = static_cast<uint32_t>(buf.size());
  session->send_receive(buf, this->get_timeout());
  auto std_reply = ::nprpc::impl::handle_standart_reply(buf);
  if (std_reply != 0) { throw ::nprpc::Exception("Unknown Error"); }
  session->ctx().stream_manager->set_reader_unreliable(stream_id, true);
  session->ctx().stream_manager->defer_stream_start(stream_id);
  session->ctx().stream_manager->on_reply_sent();
  return { std::move(writer), std::move(reader) };
}

void IGameServer_Servant::dispatch(::nprpc::SessionContext& ctx, [[maybe_unused]] bool from_parent) {
  assert(ctx.rx_buffer != nullptr);
  auto* header = static_cast<::nprpc::impl::Header*>(ctx.rx_buffer->data().data());
  if (header->msg_id == ::nprpc::impl::MessageId::StreamInitialization) {
    ::nprpc::impl::flat::StreamInit_Direct init(*ctx.rx_buffer, sizeof(::nprpc::impl::Header));
    switch(init.func_idx()) {
      case 0: {
        forge_game_M1_Direct ia(*ctx.rx_buffer, 48);
        if ( !check_1Fu64(*ctx.rx_buffer, ia) ) {
          ::nprpc::impl::make_simple_answer(ctx, ::nprpc::impl::MessageId::Error_BadInput);
          break;
        }
        uint64_t __arg1;
  __arg1 = ia._1();

        ::nprpc::StreamReader<std::vector<uint8_t>> __reader(ctx, init.stream_id());
        ::nprpc::StreamWriter<std::vector<uint8_t>> __writer(ctx, init.stream_id());
        ::nprpc::BidiStream<std::vector<uint8_t>, std::vector<uint8_t>> __stream(std::move(__reader), std::move(__writer));
        auto __task = this->Play(std::move(__arg1), std::move(__stream));
        if (__task.done()) __task.rethrow_if_exception();
        ctx.stream_manager->start_task_after_reply(init.stream_id(), std::move(__task));
        break;
      }
      case 1: {
        forge_game_M1_Direct ia(*ctx.rx_buffer, 48);
        if ( !check_1Fu64(*ctx.rx_buffer, ia) ) {
          ::nprpc::impl::make_simple_answer(ctx, ::nprpc::impl::MessageId::Error_BadInput);
          break;
        }
        uint64_t __arg1;
  __arg1 = ia._1();

        ::nprpc::StreamReader<std::vector<uint8_t>> __reader(ctx, init.stream_id());
        ::nprpc::StreamWriter<std::vector<uint8_t>> __writer(ctx, init.stream_id());
        ::nprpc::BidiStream<std::vector<uint8_t>, std::vector<uint8_t>> __stream(std::move(__reader), std::move(__writer));
        auto __task = this->Fresh(std::move(__arg1), std::move(__stream));
        if (__task.done()) __task.rethrow_if_exception();
        ctx.stream_manager->start_task_after_reply(init.stream_id(), std::move(__task));
        break;
      }
      default:
        ::nprpc::impl::make_simple_answer(ctx, ::nprpc::impl::MessageId::Error_UnknownFunctionIdx);
        break;
    }
    return;
  }
  ::nprpc::impl::flat::CallHeader_Direct __ch(*ctx.rx_buffer, sizeof(::nprpc::impl::Header));
  switch(__ch.function_idx()) {
    default:
      ::nprpc::impl::make_simple_answer(ctx, ::nprpc::impl::MessageId::Error_UnknownFunctionIdx);
  }
}

} // module lava::forge::game
