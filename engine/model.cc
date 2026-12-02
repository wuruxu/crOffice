#include "crOffice/engine/model.h"

#include "url/gurl.h"

#include <algorithm>
#include <cmath>

#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"

#include "third_party/icu/source/common/unicode/uloc.h"
#include "ui/gfx/color_conversions.h"
#include "ui/gfx/color_utils.h"

namespace croffice::ooxml {
namespace {
constexpr std::string_view kMc = "http://schemas.openxmlformats.org/markup-compatibility/2006";

std::string ThemeScript(const std::string& language) {
  if (language.empty()) return {};
  UErrorCode status = U_ZERO_ERROR;
  char locale[ULOC_FULLNAME_CAPACITY];
  int locale_length = uloc_addLikelySubtags(language.c_str(), locale, sizeof(locale), &status);
  if (U_FAILURE(status) || locale_length >= static_cast<int>(sizeof(locale))) return {};
  char script[ULOC_SCRIPT_CAPACITY];
  int length = uloc_getScript(locale, script, sizeof(script), &status);
  if (U_FAILURE(status)) return {};
  std::string result(script, length);
  return result == "Kore" ? "Hang" : result;
}

bool Understands(Node* choice, std::string_view prefix) {
  const Node* element = choice;
  const std::string declaration = "xmlns:" + std::string(prefix);
  for (; element; element = element->parent) {
    for (const auto& a : element->attrs) {
      if (a.name != declaration) continue;
      if (a.value == "http://schemas.microsoft.com/office/word/2010/wordprocessingShape" ||
          a.value == "http://schemas.microsoft.com/office/word/2010/wordprocessingGroup")
        return SupportsWordShapeChoice(*choice);
      if (a.value == "http://schemas.microsoft.com/office/powerpoint/2010/main")
        return First(choice->First(P, "transition"), P, "fade") != nullptr;
      Ns ns = Namespace(a.value);
      return ns == W || ns == S || ns == P || ns == A;
    }
  }
  return false;
}
}  // namespace

std::string ThemeTypeface(Node* group, std::string_view slot, const std::string& language,
                          const std::string& alternate) {
  auto family = Attr(First(group, A, slot), "typeface");
  if (!family.empty() || !group || slot == "latin") return family;
  for (const auto* lang : {&language, &alternate}) {
    const auto script = ThemeScript(*lang);
    const bool east = script == "Hans" || script == "Hant" || script == "Jpan" || script == "Hang" ||
                      script == "Hani" || script == "Bopo" || script == "Yiii";
    if (script.empty() || script == "Latn" || (slot == "ea") != east) continue;
    for (auto* entry : group->All(A, "font"))
      if (entry->Attr("script") == script && !entry->Attr("typeface").empty()) return entry->Attr("typeface");
  }
  return {};
}

std::string ExternalOfficeLink(const std::string& address, const std::string& anchor) {
  GURL url(address);
  if (!url.is_valid() || !(url.SchemeIsHTTPOrHTTPS() || url.SchemeIs("mailto"))) return {};
  if (!anchor.empty()) {
    GURL::Replacements replace;
    replace.SetRefStr(anchor);
    url = url.ReplaceComponents(replace);
  }
  return kExternalLink + url.spec();
}

bool IsAlternate(const Node& node) {
  return node.uri == kMc && node.Local() == "AlternateContent";
}

Node* SelectBranch(Node& alternate) {
  Node* fallback = nullptr;
  for (const auto& branch : alternate.children) {
    if (branch->uri != kMc) continue;
    if (branch->Local() == "Fallback") fallback = branch.get();
    if (branch->Local() != "Choice") continue;
    const auto required = branch->Attr("Requires");
    auto prefixes = base::SplitStringPiece(required, base::kWhitespaceASCII,
                                          base::TRIM_WHITESPACE, base::SPLIT_WANT_NONEMPTY);
    if (!prefixes.empty() && std::ranges::all_of(prefixes, [&](auto prefix) {
          return Understands(branch.get(), prefix);
        })) return branch.get();
  }
  return fallback;
}

Node* First(Node* node, Ns ns, std::string_view local) {
  return node ? node->First(ns, local) : nullptr;
}
std::optional<TextOverflow> ReadTextOverflow(Node* body) {
  const auto value = Attr(body, "vertOverflow");
  if (value == "clip") return TextOverflow::kClip;
  if (value == "ellipsis") return TextOverflow::kEllipsis;
  if (value == "overflow") return TextOverflow::kOverflow;
  return {};
}

std::string Attr(Node* node, std::string_view key, Ns ns) {
  return node ? node->Attr(key, ns) : "";
}
std::string Value(Node* node) { return node ? node->Value() : ""; }
double DrawingPercent(std::string_view value, double fallback, double low, double high) {
  const bool percent = value.ends_with('%');
  if (percent) value.remove_suffix(1);
  double number;
  if (!base::StringToDouble(value, &number) || !std::isfinite(number)) return fallback;
  return std::clamp(number / (percent ? 100.0 : 100000.0), low, high);
}

gfx::RectF PictureSource(Node* fill) {
  auto* crop = First(fill, A, "srcRect");
  auto edge = [&](const char* key) { return DrawingPercent(Attr(crop, key), 0, -100, 100); };
  double left = edge("l"), top = edge("t");
  return gfx::RectF(left, top, 1 - left - edge("r"), 1 - top - edge("b"));
}

uint32_t ApplyDrawingColorTransforms(Node* source, uint32_t color) {
  if (source->children.empty()) return color;
  double alpha = SkColorGetA(color) / 255.;
  color_utils::HSL hsl;
  color_utils::SkColorToHSL(color | SK_ColorBLACK, &hsl);
  for (const auto& child : source->children) {
    if (child->Is(A, "lumMod")) hsl.l *= DrawingPercent(child->Attr("val"), 1, 0, 1000);
    else if (child->Is(A, "lumOff")) hsl.l += DrawingPercent(child->Attr("val"), 0, -1, 1);
    else if (child->Is(A, "hueMod")) hsl.h = std::fmod(hsl.h * DrawingPercent(child->Attr("val"), 1, 0, 1000), 1.);
    else if (child->Is(A, "hueOff")) {
      int angle;
      if (base::StringToInt(child->Attr("val"), &angle)) {
        hsl.h += angle / 21600000.;
        hsl.h -= std::floor(hsl.h);
      }
    } else if (child->Is(A, "satOff")) hsl.s += DrawingPercent(child->Attr("val"), 0, -1, 1);
    else if (child->Is(A, "satMod")) hsl.s *= DrawingPercent(child->Attr("val"), 1, 0, 1000);
    else if (child->Is(A, "tint") || child->Is(A, "shade")) {
      // XYZ is linear in the light components, as required for a DrawingML mix.
      auto srgb = SkColor4f::FromColor(color_utils::HSLToSkColor(hsl, 255));
      auto [x, y, z] = gfx::SRGBToXYZD50(srgb.fR, srgb.fG, srgb.fB);
      float base = child->Is(A, "tint") ? 1.f : 0.f;
      auto [bx, by, bz] = gfx::SRGBToXYZD50(base, base, base);
      float amount = DrawingPercent(child->Attr("val"), 1, 0, 1);
      auto [r, g, b] = gfx::XYZD50ToSRGB(std::lerp(bx, x, amount), std::lerp(by, y, amount), std::lerp(bz, z, amount));
      color_utils::SkColorToHSL(SkColor4f{r, g, b, 1}.toSkColor(), &hsl);
    } else if (child->Is(A, "alpha")) alpha = DrawingPercent(child->Attr("val"), 1, 0, 1);
    else if (child->Is(A, "alphaMod")) alpha *= DrawingPercent(child->Attr("val"), 1, 0, 1000);
    else if (child->Is(A, "alphaOff")) alpha += DrawingPercent(child->Attr("val"), 0, -1, 1);
    else continue;
    alpha = std::clamp(alpha, 0., 1.);
    hsl.s = std::clamp(hsl.s, 0., 1.);
    hsl.l = std::clamp(hsl.l, 0., 1.);
  }
  return color_utils::HSLToSkColor(hsl, static_cast<int>(255 * alpha + .5));
}

static DrawingLinePattern::Dash LineDash(std::string_view value) {
  using Dash = DrawingLinePattern::Dash;
  if (value == "dot") return Dash::kDot;
  if (value == "dash") return Dash::kDash;
  if (value == "lgDash") return Dash::kLongDash;
  if (value == "dashDot") return Dash::kDashDot;
  if (value == "lgDashDot") return Dash::kLongDashDot;
  if (value == "lgDashDotDot") return Dash::kLongDashDotDot;
  if (value == "sysDash") return Dash::kSystemDash;
  if (value == "sysDot") return Dash::kSystemDot;
  if (value == "sysDashDot") return Dash::kSystemDashDot;
  if (value == "sysDashDotDot") return Dash::kSystemDashDotDot;
  return Dash::kSolid;
}

void ReadLineDash(Node* line, DrawingLinePattern& pattern) {
  using Join = DrawingLinePattern::Join;
  if (First(line, A, "round")) pattern.join = Join::kRound;
  else if (First(line, A, "bevel")) pattern.join = Join::kBevel;
  else if (auto* miter = First(line, A, "miter")) {
    pattern.join = Join::kMiter;
    pattern.miter = DrawingPercent(miter->Attr("lim"), 8, 0, 1000);
  }
  if (auto* preset = First(line, A, "prstDash")) {
    pattern.preset = LineDash(preset->Attr("val"));
    pattern.intervals.clear();
  } else if (auto* custom = First(line, A, "custDash")) {
    pattern.preset = DrawingLinePattern::Dash::kSolid;
    pattern.intervals.clear();
    for (const auto& part : custom->children) {
      if (!part->Is(A, "ds")) continue;
      const auto dash = DrawingPercent(part->Attr("d"), -1, 0, 1000000);
      const auto space = DrawingPercent(part->Attr("sp"), -1, 0, 1000000);
      if (dash < 0 || space < 0) { pattern.intervals.clear(); return; }
      pattern.intervals.push_back(dash);
      pattern.intervals.push_back(space);
    }
    if (std::ranges::none_of(pattern.intervals, [](float per_unit) { return per_unit > 0; }))
      pattern.intervals.clear();
  }
}

int Units(std::string_view value, double per_pixel, int fallback, int low, int high) {
  int64_t n;
  if (!base::StringToInt64(value, &n)) return fallback;
  return static_cast<int>(std::clamp(std::round(n / per_pixel), double(low), double(high)));
}
const Relationship* Related(const Relationships& links, std::string_view role) {
  for (const auto& [id, link] : links)
    if (link.Is(role)) return &link;
  return nullptr;
}
bool ContentType(const Package& package, const std::string& path, std::string_view suffix) {
  return package.Type(path) ==
      "application/vnd.openxmlformats-officedocument." + std::string(suffix) + "+xml";
}

Model::Model(Package& p, OfficeDocument& document) : package(p), doc(document) {}
Model::~Model() = default;
bool Model::AccountText(size_t units) {
  if (units > (16u << 20) - text_units_) return false;
  text_units_ += units;
  return true;
}

bool Model::Add(Block block, Binding binding) {
  if (bindings.size() >= kMaxDocumentBlocks || doc->sections.empty()) return false;
  if (block.runs.empty()) block.runs.emplace_back();
  // Many cells can reference a single large shared string. Bound the
  // materialized editor model independently of the compressed and XML sizes.
  if (block.runs.size() > 400000 - run_count_) return false;
  run_count_ += block.runs.size();
  if (!AccountText(block.formula_text.size())) return false;
  const size_t hint_units = block.runs.front().phonetics.size() * (sizeof(PhoneticSpan) / sizeof(char16_t));
  if (!AccountText(hint_units)) return false;
  for (size_t i = 0; i < block.runs.size(); ++i) {
    if (!AccountText(block.runs[i].text.size())) return false;
    block.runs[i].origin = i;
  }
  block.source_index = doc->blocks.size();
  block.original = block.runs;
  block.original_alignment = block.alignment;
  block.editable &= !package->signed_package && !doc->opening_viewport;
  block.section = doc->format == "docx" ? word_section : doc->sections.size() - 1;
  doc->blocks.push_back(std::move(block));
  bindings.push_back(discard_row_bindings ? Binding{} : std::move(binding));
  return true;
}

bool ReadModel(Package& package, OfficeDocument& doc, DocumentEdits edits,
               std::map<std::string, std::string>& replacements, const WordFieldValues& fields) {
  Model model(package, doc);
  model.saving = !edits.empty();
  Node* root = package.Part(package.main);
  if (!root || !package.ReadLinks(package.main, model.links)) return false;
  if (root->Is(W, "document") && ContentType(package, package.main, "wordprocessingml.document.main")) {
    doc.format = "docx";
    if (!model.Word(root, edits)) return false;
  } else if (root->Is(S, "workbook") && ContentType(package, package.main, "spreadsheetml.sheet.main")) {
    doc.format = "xlsx";
    for (const auto& [index, edit] : edits.blocks)
      if (edit.new_cell) model.addressed_edits.try_emplace(*edit.new_cell);
    if (!model.Workbook(root) || !model.AppendWorksheets(root, edits.added_worksheets)) return false;
  } else if (root->Is(P, "presentation") && ContentType(package, package.main, "presentationml.presentation.main")) {
    doc.format = "pptx";
    if (!model.Slides(root)) return false;
  } else {
    return false;
  }

  for (const auto& [position, value] : fields) {
    const auto [block, run] = position;
    if (doc.format != "docx" || doc.track_revisions || block >= doc.blocks.size() ||
        run >= doc.blocks[block].original.size()) return false;
    const auto& cached_run = doc.blocks[block].original[run];
    if (cached_run.field_code.empty() || (!doc.reliable_page_fields && !cached_run.sequence_result && !cached_run.text_reference && !cached_run.toc_page))
      return false;
    auto& binding = model.bindings[block];
    if (run >= binding.leaves.size() || !model.WriteWordField(binding.leaves[run], cached_run, value)) return false;
    model.modified.insert(binding.part);
  }

  for (const auto& [index, edit] : edits.blocks) {
    if (edit.refresh_cache) {
      if (doc.format != "xlsx" || index >= model.bindings.size() || !doc.blocks[index].HasStoredFormula()) return false;
      auto& binding = model.bindings[index];
      auto* cell = binding.container.get();
      if (!cell || !cell->First(S, "f")) return false;
      model.UpdateFormulaCache(cell, edit.refreshed_cache);
      model.modified.insert(binding.part);
      continue;
    }
    if (edit.new_cell) {
      const auto& [sheet, addr] = *edit.new_cell;
      if (index < kMaxDocumentBlocks || sheet >= model.worksheets.size() || edit.runs.size() != 1 ||
          !doc.CanWriteFormula(sheet, {Aggregate::kUnevaluated, {}, addr, {}})) return false;
      Block cell;
      cell.section = sheet;
      cell.row = addr.row;
      cell.column = addr.column;
      cell.sheet_value = SheetValue::kBlank;
      cell.cell_style = doc.worksheet_styles[sheet].At(addr);
      auto& binding = model.addressed_edits.at(*edit.new_cell);
      if (binding.container) {
        cell = doc.ExpandScalar(sheet, addr, doc.worksheet_styles[sheet].scalars->at(addr));
      } else binding.part = model.worksheets[sheet];
      if (!model.UpdateCell(binding, cell, edit.runs)) return false;
      model.modified.insert(binding.part);
      continue;
    }
    if (edit.sheet_formula) {
      if (!model.UpdateFormula(*edit.sheet_formula)) return false;
      continue;
    }
    const auto& runs = edit.runs;
    if (index >= model.bindings.size() || !doc.blocks[index].editable || runs.empty()) return false;
    auto& binding = model.bindings[index];
    const Block& block = doc.blocks[index];
    for (const auto& run : runs) {
      std::string utf8;
      if (run.origin >= block.original.size() ||
          !base::UTF16ToUTF8(run.text.data(), run.text.size(), &utf8)) return false;
      for (char16_t c : run.text)
        if (doc.format != "xlsx" && ((c < 32 && c != 9 && c != 10 && c != 13) ||
                                     c == 0xfffe || c == 0xffff)) return false;
    }
    if (doc.format == "docx") {
      if (!model.UpdateWord(binding, block, edit)) return false;
    } else if (doc.format == "xlsx") {
      if (runs.size() != block.original.size() || !model.UpdateCell(binding, block, runs)) return false;
    } else {
      if (!std::ranges::is_sorted(runs, {}, &Run::origin)) return false;
      if (edit.slide_size && !model.ResizeSlideShape(binding, block, *edit.slide_size)) return false;
      model.UpdateSlide(binding, block, edit);
    }
    model.modified.insert(binding.part);
  }
  for (const auto& [shape, offset] : edits.shape_offsets)
    if (doc.format != "pptx" || !model.WriteShapeOffset(shape, offset)) return false;
  if ((!edits.shape_offsets.empty() || !doc.fitted_slide_sizes.empty()) && !model.WriteSlideConnections(edits.shape_offsets)) return false;
  for (const auto& [shape, rgb] : edits.shape_fills)
    if (doc.format != "pptx" || !model.WriteShapeFill(shape, rgb)) return false;
  if (!edits.cell_formats.empty() && (doc.format != "xlsx" || !model.WriteCellFormats(edits))) return false;
  if (edits.workbook_tabs && (doc.format != "xlsx" || !model.WriteWorkbookTabs(root, *edits.workbook_tabs))) return false;
  for (const auto& [sheet, address] : edits.sheet_selections)
    if (doc.format != "xlsx" || !model.WriteSheetSelection(sheet, address)) return false;
  for (const auto& [track, size] : edits.track_sizes)
    if (doc.format != "xlsx" || !model.WriteTrackSize(track, size, edits.automatic_column_sizes.contains(track))) return false;
  if (edits.extend_table && (doc.format != "xlsx" || !model.ExtendTable(edits.extend_table->first, edits.extend_table->second))) return false;
  if (edits.filter && (doc.format != "xlsx" || !model.WriteValueFilter(*edits.filter))) return false;
  if (edits.refresh_pivots && (doc.format != "xlsx" || !model.RefreshPivotTables(root))) return false;
  if ((!edits.blocks.empty() || edits.filter || edits.extend_table || (edits.refresh_pivots && !model.modified.empty())) && doc.format == "xlsx" && !model.FinishWorkbook()) return false;
  if (doc.format == "xlsx" && !model.WriteChartCaches(edits)) return false;
  for (const auto& path : model.modified)
    replacements.emplace(path, package.xml.at(path)->Serialize());
  return true;
}
}  // namespace croffice::ooxml
