#ifndef CROFFICE_QWEN_COMMAND_H_
#define CROFFICE_QWEN_COMMAND_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "base/functional/callback.h"
#include "base/types/expected.h"
#include "base/values.h"
#include "crOffice/office_document.h"
#include "crOffice/qwen_edit_check.h"

namespace croffice {

struct QwenWordEdit {
  enum class Scope { kSelection, kParagraph, kLine };
  Scope scope;
  std::u16string match;
  std::variant<CharacterFormat, std::u16string> change;
  bool append_at_end = false;
};

struct QwenAreaEdit {
  QwenArea target;
  std::u16string match;
  // An empty match sets the whole story or formats all of its text.
  std::variant<CharacterFormat, std::u16string> change;
};

struct QwenPageEdit {
  base::DictValue fields;
  bool entire_document;
  bool NeedsUnit() const;
  std::optional<PageSetup> Resolve(std::string_view missing_unit) const;
};

using QwenCommand = std::variant<QwenWordEdit, QwenAreaEdit, QwenPageEdit, SheetCommand>;
// Errors are localized crOffice message IDs. The client lives on the UI sequence.
using QwenResult = base::expected<QwenCommand, int>;
using QwenCallback = base::OnceCallback<void(QwenResult)>;
void WarmUpQwenCommand(bool worksheet);
uint64_t InterpretQwenCommand(bool worksheet, std::string instruction, QwenCallback callback);
void CancelQwenCommand(uint64_t id);

}  // namespace croffice

#endif  // CROFFICE_QWEN_COMMAND_H_
