#pragma once

#include <string>

namespace inferdeck::gateway {

std::string mask_config_secrets(std::string text);
std::string restore_config_secrets(std::string submitted,
                                   const std::string& current);
/// True when a credential field still holds the mask instead of a real value.
bool has_unresolved_config_secret(const std::string& text);

}
