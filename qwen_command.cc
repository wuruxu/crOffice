#include "crOffice/qwen_command.h"

#include <map>
#include <cmath>

#include "base/strings/string_number_conversions.h"

#include "base/base_paths.h"
#include "base/command_line.h"
#include "base/functional/bind.h"
#include "base/no_destructor.h"
#include "base/path_service.h"
#include "base/process/kill.h"
#include "base/process/launch.h"
#include "base/task/single_thread_task_runner.h"
#include "crOffice/qwen_edit_check.h"
#include "crOffice/qwen_page_setup.h"
#include "crOffice/qwen_service.h"
#include "crOffice/qwen_service.mojom.h"
#include "mojo/public/cpp/bindings/remote.h"
#include "mojo/public/cpp/platform/platform_channel.h"
#include "mojo/public/cpp/system/invitation.h"

#include <algorithm>
#include <memory>
#include <string_view>

#include "base/json/json_reader.h"
#include "base/strings/utf_string_conversions.h"
#include "base/values.h"
#include "crOffice/grit/croffice_strings.h"

namespace croffice {
namespace {

bool ValidLiteral(std::string_view text) {
  return text.size() <= 4096 &&
         std::ranges::none_of(text, [](unsigned char c) { return c < 0x20; }) &&
         !text.contains("\xEF\xBF\xBE") && !text.contains("\xEF\xBF\xBF");
}

bool ValidLiteral(const std::string* text) {
  return text && ValidLiteral(*text);
}

QwenResult ParseEdit(bool worksheet, std::string_view instruction, const base::DictValue& envelope) {
  const auto invalid = base::unexpected(IDS_CROFFICE_AI_UNSUPPORTED);
  if (!worksheet) {
    if (auto verified = ReadQwenPageSetup(instruction)) {
      if (*verified != envelope) return invalid;
      return QwenPageEdit{std::move(*verified->FindDict("fields")), *verified->FindBool("entireDocument")};
    }
  }
  const auto area = worksheet ? std::nullopt : FindQwenArea(instruction);
  const auto* payload = &envelope;
  if (area) {
    const auto* part = envelope.FindString("target");
    payload = envelope.FindDict("edit");
    if (!payload || !part || *part != area->PartName()) return invalid;
    if (area->part == QwenArea::Part::kPage) {
      if (envelope.size() != 2) return invalid;
    } else {
      const auto* sections = envelope.FindString("sections");
      const auto* pages = envelope.FindString("pages");
      if (envelope.size() != 4 || !sections || !pages || *sections != area->SectionName() ||
          *pages != area->PagesName()) return invalid;
    }
  }
  const auto& edit = *payload;
  const auto* op = edit.FindString("op");
  if (!op) return invalid;
  if (worksheet) {
    const auto* function = edit.FindString("function");
    const auto* source = edit.FindString("range");
    const auto* destination = edit.FindString("target");
    if (*op != "aggregate" || edit.size() != 4 || !function || !source || !destination) return invalid;
    const auto range = CellRange::Parse(*source);
    const auto target = CellAddress::Parse(*destination);
    if (!range || !target || range->Contains(*target)) return invalid;
    Aggregate operation;
    if (*function == "SUM") operation = Aggregate::kSum;
    else if (*function == "AVERAGE") operation = Aggregate::kAverage;
    else if (*function == "MIN") operation = Aggregate::kMin;
    else if (*function == "MAX") operation = Aggregate::kMax;
    else if (*function == "COUNT") operation = Aggregate::kCount;
    else return invalid;
    if (!MatchesQwenSheetInstruction(instruction, *function, range->first.Name(), range->last.Name(),
                                     target->Name())) return invalid;
    return SheetCommand{operation, *range, *target, {}};
  }
  if (area) {
    const auto* match = edit.FindString("match");
    const auto* text = edit.FindString("text");
    const auto* name = edit.FindString("name");
    const auto* size = edit.FindString("size");
    if (!MatchesQwenAreaInstruction(instruction, *op, match ? *match : "", text ? *text : "",
                                    name ? *name : "", size ? *size : "")) return invalid;
    if (*op == "set" || *op == "replace") {
      if (!ValidLiteral(text) || (*op == "replace" && !ValidLiteral(match)) ||
          edit.size() != (*op == "set" ? 2u : 3u)) return invalid;
      return QwenAreaEdit{*area, match ? base::UTF8ToUTF16(*match) : std::u16string(),
                          base::UTF8ToUTF16(*text)};
    }
    CharacterFormat patch;
    if (*op == "bold" && edit.size() == 1) patch.bold = true;
    else if (*op == "font" && edit.size() == 3 && ValidLiteral(name) && size) {
      if (name->size() > 255) return invalid;
      if (!name->empty()) patch.family = *name;
      if (!size->empty()) {
        double points;
        if (!base::StringToDouble(*size, &points) || !std::isfinite(points) || points < 0.5 ||
            points > 384 || std::floor(2 * points) != 2 * points) return invalid;
        patch.half_points = static_cast<int>(2 * points);
      }
    } else return invalid;
    return QwenAreaEdit{*area, {}, std::move(patch)};
  }
  const auto* scope_name = edit.FindString("scope");
  if (!scope_name) return invalid;
  QwenWordEdit::Scope scope;
  if (*scope_name == "selection") scope = QwenWordEdit::Scope::kSelection;
  else if (*scope_name == "paragraph") scope = QwenWordEdit::Scope::kParagraph;
  else if (*scope_name == "line") scope = QwenWordEdit::Scope::kLine;
  else return invalid;

  if (*op == "append" && edit.size() == 3) {
    const auto* text = edit.FindString("text");
    if (!ValidLiteral(text) || text->empty()) return invalid;
    return QwenWordEdit{scope, {}, base::UTF8ToUTF16(*text), true};
  }
  const auto* match = edit.FindString("match");
  if (*op == "replace" && edit.size() == 4) {
    const auto* text = edit.FindString("text");
    if (!ValidLiteral(match) || !ValidLiteral(text)) return invalid;
    return QwenWordEdit{scope, base::UTF8ToUTF16(*match), base::UTF8ToUTF16(*text)};
  }
  const auto* style = edit.FindString("style");
  const auto enabled = edit.FindBool("enabled");
  if (*op != "format" || edit.size() != 5 || !style || !enabled) return invalid;
  std::string_view target;
  if (match) {
    if (match->empty() || !ValidLiteral(match)) return invalid;
    target = *match;
  } else {
    const auto* style_text = edit.FindString("styleText");
    if (!ValidLiteral(style_text) || style_text->empty()) return invalid;
    const auto resolved = QwenFormatTarget(instruction, *style_text);
    if (!resolved || !ValidLiteral(*resolved)) return invalid;
    target = *resolved;
  }
  CharacterFormat format;
  if (*style == "bold") format.bold = *enabled;
  else if (*style == "italic") format.italic = *enabled;
  else if (*style == "strike") format.strike = *enabled;
  else if (*style == "underline") format.underline = *enabled ? Run::Underline::kSingle : Run::Underline::kNone;
  else if (*style == "yellowHighlight") format.highlight.emplace(*enabled ? std::optional<uint32_t>(0xffff00) : std::nullopt);
  else return invalid;
  return QwenWordEdit{scope, base::UTF8ToUTF16(target), format};
}

class QwenConnection {
 public:
  static QwenConnection& Get() {
    static base::NoDestructor<QwenConnection> connection;
    return *connection;
  }

  void WarmUp(bool sheet) {
    if (Connect()) remote_->WarmUp(sheet ? mojom::DocumentKind::kSheet : mojom::DocumentKind::kWord);
  }

  uint64_t Interpret(bool sheet, std::string instruction, QwenCallback callback) {
    if (!Connect()) {
      base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE,
          base::BindOnce(std::move(callback), QwenResult(base::unexpected(IDS_CROFFICE_AI_RESPONSE_ERROR))));
      return 0;
    }
    const uint64_t id = ++next_id_;
    callbacks_.emplace(id, std::move(callback));
    auto complete = base::BindOnce(&QwenConnection::Complete, base::Unretained(this), id, sheet, instruction);
    remote_->Interpret(id, sheet ? mojom::DocumentKind::kSheet : mojom::DocumentKind::kWord,
        std::move(instruction), std::move(complete));
    return id;
  }

  void Cancel(uint64_t id) {
    if (callbacks_.erase(id) && remote_.is_bound()) remote_->Cancel(id);
  }

  void Disconnect() {
    remote_.reset();
    if (process_.IsValid()) base::EnsureProcessTerminated(std::move(process_));
    auto callbacks = std::move(callbacks_);
    callbacks_.clear();
    for (auto& [id, reply] : callbacks)
      std::move(reply).Run(base::unexpected(IDS_CROFFICE_AI_RESPONSE_ERROR));
  }

 private:
  bool Connect() {
    if (remote_.is_bound() && remote_.is_connected()) return true;
    Disconnect();
    base::FilePath executable;
    if (!base::PathService::Get(base::FILE_EXE, &executable)) return false;
    auto model = base::CommandLine::ForCurrentProcess()->GetSwitchValuePath(kQwenModelSwitch);
    if (model.empty()) model = executable.DirName().AppendASCII("models").AppendASCII("croffice-qwen.gguf");
    base::CommandLine command(executable);
    command.AppendSwitch(kAiServiceSwitch);
    command.AppendSwitchPath(kQwenModelSwitch, model);
    base::LaunchOptions options;
    options.kill_on_parent_death = true;
    mojo::PlatformChannel channel;
    channel.PrepareToPassRemoteEndpoint(&options, &command);
    process_ = base::LaunchProcess(command, options);
    channel.RemoteProcessLaunchAttempted();
    if (!process_.IsValid()) return false;
    auto pipe = mojo::OutgoingInvitation::SendIsolated(channel.TakeLocalEndpoint(), "croffice-ai", process_.Handle());
    if (!pipe.is_valid()) { Disconnect(); return false; }
    remote_.Bind(mojo::PendingRemote<mojom::QwenService>(std::move(pipe), 0));
    remote_.set_disconnect_handler(base::BindOnce(&QwenConnection::Disconnect, base::Unretained(this)));
    return true;
  }

  void Complete(uint64_t id, bool sheet, std::string instruction, mojom::InferenceStatus status,
                const std::string& json) {
    auto entry = callbacks_.extract(id);
    if (entry.empty()) return;
    auto reply = std::move(entry.mapped());
    if (status == mojom::InferenceStatus::kOk && json.size() <= 16384) {
      if (auto edit = base::JSONReader::ReadDict(json, base::JSON_PARSE_RFC)) {
        std::move(reply).Run(ParseEdit(sheet, instruction, *edit));
        return;
      }
    }
    std::move(reply).Run(base::unexpected(status == mojom::InferenceStatus::kModelUnavailable
        ? IDS_CROFFICE_AI_OFFLINE : IDS_CROFFICE_AI_RESPONSE_ERROR));
  }

  mojo::Remote<mojom::QwenService> remote_;
  base::Process process_;
  uint64_t next_id_ = 0;
  std::map<uint64_t, QwenCallback> callbacks_;
};
}  // namespace

bool QwenPageEdit::NeedsUnit() const {
  for (const auto [key, field] : fields) {
    if (field.is_dict() && field.GetDict().FindString("unit")->empty()) return true;
  }
  return false;
}

std::optional<PageSetup> QwenPageEdit::Resolve(std::string_view missing_unit) const {
  PageSetup setup;
  setup.entire_document = entire_document;
  if (const auto* paper = fields.FindString("paper"))
    setup.paper = *paper == "A4" ? PageSetup::Paper::kA4 : PageSetup::Paper::kLetter;
  setup.landscape = fields.FindBool("landscape");
  for (const auto& [name, member] : {
           std::pair{"left", &PageSetup::left}, {"right", &PageSetup::right},
           {"top", &PageSetup::top}, {"bottom", &PageSetup::bottom},
           {"header", &PageSetup::header}, {"footer", &PageSetup::footer}}) {
    const auto* field = fields.FindDict(name);
    if (!field) continue;
    std::string_view unit = *field->FindString("unit");
    if (unit.empty()) unit = missing_unit;
    double scale;
    if (unit == "pt") scale = 20;
    else if (unit == "cm") scale = 1440 / 2.54;
    else if (unit == "mm") scale = 1440 / 25.4;
    else if (unit == "in") scale = 1440;
    else return {};
    const double twips = *field->FindDouble("value") * scale;
    const bool signed_margin = member == &PageSetup::top || member == &PageSetup::bottom;
    if (!std::isfinite(twips) || twips > 31680 || twips < (signed_margin ? -31680 : 0)) return {};
    setup.*member = static_cast<int>(std::round(twips));
  }
  return setup;
}

void WarmUpQwenCommand(bool sheet) { QwenConnection::Get().WarmUp(sheet); }

uint64_t InterpretQwenCommand(bool sheet, std::string instruction, QwenCallback reply) {
  return QwenConnection::Get().Interpret(sheet, std::move(instruction), std::move(reply));
}

void CancelQwenCommand(uint64_t id) { QwenConnection::Get().Cancel(id); }

void ShutdownQwenService() { QwenConnection::Get().Disconnect(); }
}  // namespace croffice
