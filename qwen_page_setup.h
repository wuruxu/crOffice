#ifndef CROFFICE_QWEN_PAGE_SETUP_H_
#define CROFFICE_QWEN_PAGE_SETUP_H_

#include <optional>
#include <string_view>

#include "base/values.h"

namespace croffice {

// Returns an envelope only when the complete instruction describes page setup.
// Lengths carry their original units. An empty unit requires user input.
std::optional<base::DictValue> ReadQwenPageSetup(std::string_view instruction);

}  // namespace croffice

#endif  // CROFFICE_QWEN_PAGE_SETUP_H_
