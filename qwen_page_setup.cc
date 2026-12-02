#include "crOffice/qwen_page_setup.h"

#include <cmath>
#include <string>
#include <utility>

#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "third_party/re2/src/re2/re2.h"

namespace croffice {
namespace {

const LazyRE2 kAssignment = {R"(\s*(?:均|都|各|分别|分別)?\s*(?:设置为|设置成|設定為|設定成|設置為|設置成|修改为|修改為|修改成|调整为|調整為|改成|改为|改為|设成|設成|设为|設為|为|為|to\b|[=:：])?\s*)"};
const LazyRE2 kMargin = {R"((?:[页頁]?[边邊]距|(?:page\s+)?margins?\b)\s*)"};
const LazyRE2 kSide = {R"((上下|左右|四周|四[边邊]|全部|上[侧側]?|下[侧側]?|左[侧側]?|右[侧側]?|top\s+and\s+bottom\b|left\s+and\s+right\b|vertical\b|horizontal\b|top\b|bottom\b|left\b|right\b|all(?:\s+four)?\b)\s*)"};
const LazyRE2 kHeader = {R"((?:(?:[页頁]眉|頁首)\s*(?:(?:距[离離]?|[离離]|到)\s*(?:[页頁]面?)?(?:[顶頂]端|[顶頂]部|上[边邊][缘緣]?|[顶頂])(?:的?距[离離])?|(?:[顶頂]端)?距[离離])|header\s+(?:distance(?:\s+from\s+(?:the\s+)?(?:page\s+)?top)?|from\s+(?:the\s+)?(?:page\s+)?top)\b)\s*)"};
const LazyRE2 kFooter = {R"((?:(?:[页頁][脚腳]|頁尾)\s*(?:(?:距[离離]?|[离離]|到)\s*(?:[页頁]面?)?(?:底端|底部|下[边邊][缘緣]?|底)(?:的?距[离離])?|(?:底端)?距[离離])|footer\s+(?:distance(?:\s+from\s+(?:the\s+)?(?:page\s+)?bottom)?|from\s+(?:the\s+)?(?:page\s+)?bottom)\b)\s*)"};
const LazyRE2 kNumber = {R"(([+-]?(?:[0-9]+(?:\.[0-9]+)?|\.[0-9]+))\s*)"};
const LazyRE2 kUnit = {R"((pt(?:s)?\b|points?\b|磅|厘米|公分|cm\b|centimet(?:er|re)s?\b|毫米|公釐|mm\b|millimet(?:er|re)s?\b|英寸|英吋|inches\b|inch\b|in\b))"};

std::string_view UnitName(std::string_view unit) {
  if (unit.empty()) return {};
  if (unit == "厘米" || unit == "公分" || unit == "cm" || unit.starts_with("centimet")) return "cm";
  if (unit == "毫米" || unit == "公釐" || unit == "mm" || unit.starts_with("millimet")) return "mm";
  if (unit == "英寸" || unit == "英吋" || unit.starts_with("in")) return "in";
  return "pt";
}

bool AddLength(std::string_view& input, bool had_margin, base::DictValue& fields) {
  std::string_view side;
  if (RE2::Consume(&input, *kHeader)) side = "header";
  else if (RE2::Consume(&input, *kFooter)) side = "footer";
  else {
    bool margin = RE2::Consume(&input, *kMargin);
    const bool named_side = RE2::Consume(&input, *kSide, &side);
    if (!margin && named_side) margin = RE2::Consume(&input, *kMargin);
    if (!margin && !(named_side && had_margin)) return false;
  }
  RE2::Consume(&input, *kAssignment);
  std::string_view number, unit;
  double value;
  if (!RE2::Consume(&input, *kNumber, &number) ||
      !base::StringToDouble(number, &value) || !std::isfinite(value)) return false;
  // In "set margins to 3 in this section", "in" introduces a scope.
  static const LazyRE2 in_scope = {R"(^in\s+(?:the\s+)?(?:this|current|whole|entire|all)\b)"};
  if (!RE2::PartialMatch(input, *in_scope)) RE2::Consume(&input, *kUnit, &unit);
  // A side can be set only once, including sides assigned by a pair or by "all".
  auto add = [&](std::string_view field) {
    if (fields.contains(field)) return false;
    base::DictValue length;
    length.Set("value", value);
    length.Set("unit", UnitName(unit));
    fields.Set(field, std::move(length));
    return true;
  };
  if (side == "header" || side == "footer") return add(side);
  if ((side.starts_with("上") && side != "上下") || side == "top") return add("top");
  if (side.starts_with("下") || side == "bottom") return add("bottom");
  if ((side.starts_with("左") && side != "左右") || side == "left") return add("left");
  if (side.starts_with("右") || side == "right") return add("right");
  if (side == "上下" || side.starts_with("top") || side == "vertical") return add("top") && add("bottom");
  if (side == "左右" || side.starts_with("left") || side == "horizontal") return add("left") && add("right");
  return add("top") && add("bottom") && add("left") && add("right");
}

}  // namespace

std::optional<base::DictValue> ReadQwenPageSetup(std::string_view instruction) {
  std::string text = base::ToLowerASCII(instruction);
  static const LazyRE2 document = {R"((?:(?:for|of|in|throughout)\s+)?(?:the\s+)?(?:entire\s+document\b|whole\s+document\b|all\s+sections\b|全文|全篇|整[个個份篇](?:文[档檔]|文件)|所有[节節]|全部[节節])\s*(?:的\s*)?)"};
  static const LazyRE2 current = {R"((?:(?:for|of|in)\s+)?(?:the\s+)?(?:current\s+section\b|this\s+section\b|[当當]前[节節]|本[节節])\s*(?:的\s*)?)"};
  std::string_view input = base::TrimWhitespaceASCII(text, base::TRIM_ALL);
  static const LazyRE2 lead = {R"((?:(?:请|請|把|将|將|please\b|set\b|change\b|switch\b|the\b)\s*)+)"};
  static const LazyRE2 paper_label = {R"((?:[纸紙][张張](?:大小|尺寸)|(?:paper|page)\s+size\b)\s*)"};
  static const LazyRE2 orient_label = {R"((?:(?:[页頁]面|[纸紙][张張])?方向|(?:page\s+)?orientation\b)\s*)"};
  static const LazyRE2 page_label = {R"((?:[页頁]面|[纸紙][张張]|(?:page|paper)\b)\s*)"};
  static const LazyRE2 paper = {R"((a4\b|(?:us\s+)?letter\b)\s*(?:[纸紙](?:[张張])?)?)"};
  static const LazyRE2 orientation = {R"((横向|橫向|[纵縱]向|[直竖豎]向|landscape\b|portrait\b))"};
  static const LazyRE2 separator = {R"(\s*(?:[,，、;；]\s*)?(?:(?:并且|並且|并|並|和|及|and\b)\s*)?)"};
  static const LazyRE2 end = {R"(\s*[。.]?\s*)"};
  base::DictValue fields;
  std::optional<bool> entire;
  while (!input.empty()) {
    RE2::Consume(&input, *lead);
    const bool all_sections = RE2::Consume(&input, *document);
    if (all_sections || RE2::Consume(&input, *current)) {
      if (entire.has_value()) return {};
      entire = all_sections;
      // A trailing scope qualifies the whole instruction. A scope between
      // settings could qualify only the following settings.
      if (!fields.empty()) {
        if (!RE2::FullMatch(input, *end)) return {};
        break;
      }
      static const LazyRE2 after_scope = {R"((?:[,，:：]\s*)?)"};
      RE2::Consume(&input, *after_scope);
      RE2::Consume(&input, *lead);
    }
    RE2::Consume(&input, *kAssignment);
    const bool wants_paper = RE2::Consume(&input, *paper_label);
    const bool wants_direction = !wants_paper && RE2::Consume(&input, *orient_label);
    const bool named_page = !wants_paper && !wants_direction && RE2::Consume(&input, *page_label);
    if (wants_paper || wants_direction || named_page) RE2::Consume(&input, *kAssignment);
    std::string_view word;
    if (!wants_direction && RE2::Consume(&input, *paper, &word)) {
      if (fields.contains("paper")) return {};
      fields.Set("paper", word == "a4" ? "A4" : "Letter");
    } else if (!wants_paper && RE2::Consume(&input, *orientation, &word)) {
      if (fields.contains("landscape")) return {};
      fields.Set("landscape", word == "横向" || word == "橫向" || word == "landscape");
    } else {
      const bool had_margin = fields.contains("top") || fields.contains("bottom") ||
                              fields.contains("left") || fields.contains("right");
      if (wants_direction || wants_paper || !AddLength(input, had_margin, fields)) return {};
    }
    if (RE2::FullMatch(input, *end)) break;
    RE2::Consume(&input, *separator);
    if (input.empty()) return {};
  }
  if (fields.empty()) return {};
  base::DictValue result;
  result.Set("op", "pageSetup");
  result.Set("entireDocument", entire.value_or(false));
  result.Set("fields", std::move(fields));
  return result;
}

}  // namespace croffice
