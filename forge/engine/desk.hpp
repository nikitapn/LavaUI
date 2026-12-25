#pragma once
// What the app's laptop and its builder of touchscreens ask, and what they are
// told: JSON, as the Swift engine has it (PLCController.swift, HMIController.swift).
#include <string>

#include "engine.hpp"

namespace forge {

/// "deploy", "stop", or "status" for how all of them are.
std::string controllerDesk(Engine& engine, const std::string& action, const std::string& controller, const std::string& source);
/// "save" or "reset" one, or "get" it.
std::string screenDesk(Engine& engine, const std::string& action, const std::string& panel, const std::string& layout);

}  // namespace forge
