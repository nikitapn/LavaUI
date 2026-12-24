#pragma once
// What a server knows a player by when they come back. Nobody else learns it:
// whoever has it is that player.
#include <filesystem>

#include "forge/net/wire.hpp"

namespace forge::net {

/// Of this process, on the server with this invitation: made at random when
/// there is none, and kept in `folder`. Another one that plays from the same
/// machine meanwhile gets another key, and comes back as that one. Empty with
/// a reason in `error` when it cannot be kept.
Bytes playerKey(const std::filesystem::path& folder, const std::filesystem::path& invitation, std::string& error);

/// Where this program keeps what is only of this machine.
std::filesystem::path stateFolder();

}  // namespace forge::net
