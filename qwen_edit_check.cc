#include "crOffice/qwen_edit_check.h"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "third_party/re2/src/re2/re2.h"

namespace croffice {
namespace {

using Terms = std::initializer_list<std::string_view>;

bool IsWordByte(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

char LowerAscii(char c) {
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c;
}

size_t TermPosition(std::string_view text, std::string_view term) {
  for (size_t pos = text.find(term); pos != text.npos; pos = text.find(term, pos + 1)) {
    const size_t end = pos + term.size();
    if ((!IsWordByte(term.front()) || !pos || !IsWordByte(text[pos - 1])) &&
        (!IsWordByte(term.back()) || end == text.size() || !IsWordByte(text[end]))) return pos;
  }
  return text.npos;
}

bool Has(std::string_view text, Terms terms) {
  return std::ranges::any_of(terms, [&](auto term) { return TermPosition(text, term) != text.npos; });
}

std::string_view Trim(std::string_view text) {
  constexpr std::string_view spaces = " \t\r\n";
  const size_t start = text.find_first_not_of(spaces);
  return start == text.npos ? std::string_view() :
      text.substr(start, text.find_last_not_of(spaces) - start + 1);
}

struct Instruction {
  std::string action;
  std::vector<std::string_view> literals;
};

struct QuotedLiteral {
  size_t consumed;
  std::string_view text;
};

// A zero length signals an opening delimiter without a closing delimiter.
std::optional<QuotedLiteral> QuoteAt(std::string_view input, bool after_word) {
  constexpr std::array<std::string_view, 3> single = {"'", "‘", "’"};
  constexpr std::array<std::string_view, 3> dual = {"\"", "“", "”"};
  struct Pair {
    std::string_view open;
    std::array<std::string_view, 3> closers;
  };
  constexpr Pair pairs[] = {{"'", single}, {"‘", single}, {"’", single},
                            {"\"", dual}, {"“", dual}, {"”", dual}, {"「", {"」"}}, {"『", {"』"}}};
  for (const auto& [open, closers] : pairs) {
    if (!input.starts_with(open) || (after_word && (open == "'" || open == "’"))) continue;
    for (size_t pos = open.size(); pos < input.size(); ++pos) {
      for (auto close : closers) {
        if (close.empty() || !input.substr(pos).starts_with(close)) continue;
        const size_t end = pos + close.size();
        if ((close == "'" || close == "’") && pos > open.size() && end < input.size() &&
            IsWordByte(input[pos - 1]) && IsWordByte(input[end])) continue;
        return QuotedLiteral{end, input.substr(open.size(), pos - open.size())};
      }
    }
    return QuotedLiteral{};
  }
  return std::nullopt;
}

// Recognize a preservation clause only if its entire subject is the rest of the
// content. A clause containing another target or verb must still be checked.
bool PreservesRemainder(std::string_view clause) {
  if (clause.starts_with("请")) clause = Trim(clause.substr(std::string_view("请").size()));
  for (std::string_view subject : {"其余文字", "其余内容", "其他文字", "其他内容", "其它内容", "其余部分",
                                   "剩余内容", "其餘文字", "其餘內容", "其他內容", "其余", "其餘"}) {
    if (clause.starts_with(subject)) {
      auto predicate = Trim(clause.substr(subject.size()));
      if (predicate == "保持不变" || predicate == "保持原样" || predicate == "不变" ||
          predicate == "不动" || predicate == "别动" || predicate == "不要改动" || predicate == "保持不變" ||
          predicate == "保持原樣") return true;
    }
    for (std::string_view prefix : {"保持", "保留", "不要修改", "不要改动", "不要改動", "不要更改"}) {
      if (!clause.starts_with(prefix)) continue;
      auto rest = Trim(clause.substr(prefix.size()));
      if (!rest.starts_with(subject)) continue;
      auto tail = Trim(rest.substr(subject.size()));
      if (prefix.starts_with("不要") ? tail.empty() :
          (tail == "不变" || tail == "不變" || tail == "原样" || tail == "原樣")) return true;
    }
  }
  return clause == "leave everything else unchanged" || clause == "keep the rest unchanged" ||
         clause == "leave the rest unchanged" || clause == "keep everything else unchanged" ||
         clause == "do not change anything else" || clause == "don't change anything else";
}

std::optional<Instruction> ReadInstruction(std::string_view input) {
  Instruction result;
  std::string clause;
  bool prohibited = false;
  auto finish_clause = [&] {
    auto rest = Trim(clause);
    if (!rest.empty() && !PreservesRemainder(rest)) {
      prohibited |= rest.starts_with("别") || rest.starts_with("別") || rest.starts_with("勿");
      if (!result.action.empty()) result.action += ' ';
      result.action.append(rest);
    }
    clause.clear();
  };
  while (!input.empty()) {
    if (auto quote = QuoteAt(input, !clause.empty() && IsWordByte(clause.back()))) {
      if (!quote->consumed) return std::nullopt;
      result.literals.push_back(quote->text);
      input.remove_prefix(quote->consumed);
      if (clause.empty() || clause.back() != ' ') clause += ' ';
      clause += "# ";
      continue;
    }
    bool consumed = false;
    for (std::string_view separator : {"，", "。", "；", ",", ";", ".", "\n"}) {
      if (!input.starts_with(separator)) continue;
      if (separator == "." && !clause.empty() && clause.back() >= '0' && clause.back() <= '9' &&
          input.size() > 1 && input[1] >= '0' && input[1] <= '9') continue;
      finish_clause();
      input.remove_prefix(separator.size());
      consumed = true;
      break;
    }
    if (consumed) continue;
    char c = LowerAscii(input.front());
    if (c == ' ' || c == '\t' || c == '\r') {
      if (!clause.empty() && clause.back() != ' ') clause += ' ';
    } else {
      clause += c;
    }
    input.remove_prefix(1);
  }
  finish_clause();
  auto& action = result.action;
  // A final coordinated aside can also be introduced without punctuation.
  for (std::string_view conjunction : {"并", "並", "且", " and ", " but "}) {
    size_t split = action.rfind(conjunction);
    if (split != action.npos && PreservesRemainder(Trim(std::string_view(action).substr(split + conjunction.size()))))
      action.resize(split);
  }
  if (prohibited || Trim(action).empty() ||
      Has(action, {"不要", "请勿", "請勿", "切勿", "禁止", "无需", "無需", "无须", "無須", "不必", "不需要",
                   "不许", "暂不", "先不", "先别", "先別", "请别", "請別", "千万别", "别把", "别将", "别给",
                   "别删", "别改", "别写", "维持现状", "保持现状", "保持原样", "保持不变", "保持原貌",
                   "保持原樣", "保持不變", "do not", "don't", "don’t", "never", "leave unchanged", "no changes"}))
    return std::nullopt;
  return result;
}

std::string LowerCell(std::string_view name) {
  std::string result(name);
  std::ranges::transform(result, result.begin(), LowerAscii);
  return result;
}

bool AddressesMatch(std::string_view action, std::string_view first, std::string_view last,
                    std::string_view target) {
  auto begin = TermPosition(action, LowerCell(first));
  auto end = TermPosition(action, LowerCell(last));
  auto dest = TermPosition(action, LowerCell(target));
  if (begin == action.npos || end == action.npos || dest == action.npos) return false;
  if (first != last) {
    if (end < begin + first.size()) return false;
    auto separator = Trim(action.substr(begin + first.size(), end - begin - first.size()));
    return (separator == ":" || separator == "：" || separator == "到" || separator == "至" ||
            separator == "to" || separator == "through" || separator == "up to") &&
           (dest < begin || dest >= end + last.size());
  }
  // With one source cell, mere presence cannot distinguish source and destination.
  auto before = Trim(action.substr(0, dest));
  auto after = Trim(action.substr(dest + target.size()));
  for (std::string_view cue : {"写入", "寫入", "放到", "放在", "填入", "存入", "输出到", "在", "into", "to", "in", "at"}) {
    if (!before.ends_with(cue)) continue;
    size_t pos = before.size() - cue.size();
    if (!IsWordByte(cue.front()) || !pos || !IsWordByte(before[pos - 1])) return true;
  }
  return after.starts_with("=");
}

}  // namespace

namespace {

struct AreaInstruction {
  QwenArea target;
  Instruction words;
};

// Consume a selector only once. Leftover selectors and qualifiers must still
// match the complete action below, so "page 3" cannot become "all headers".
std::optional<AreaInstruction> ReadArea(std::string_view instruction) {
  auto parsed = ReadInstruction(instruction);
  if (!parsed || parsed->action.contains('@') || parsed->action.contains('~') ||
      parsed->action.contains('%') || static_cast<size_t>(std::ranges::count(parsed->action, '#')) != parsed->literals.size()) return {};
  std::string& action = parsed->action;
  QwenArea area{QwenArea::Part::kPage, QwenArea::Sections::kDocument, QwenArea::Pages::kDefault};
  static const LazyRE2 header = {R"(页眉|頁眉|頁首|\bheaders?\b)"};
  static const LazyRE2 footer = {R"(页脚|頁腳|頁尾|\bfooters?\b)"};
  static const LazyRE2 page = {R"(当前页面|当前页|本页面|本页|當前頁面|當前頁|本頁面|本頁|\b(?:the )?(?:current|this) page\b)"};
  if (RE2::Replace(&action, *header, "@")) area.part = QwenArea::Part::kHeader;
  else if (RE2::Replace(&action, *footer, "@")) area.part = QwenArea::Part::kFooter;
  else if (RE2::Replace(&action, *page, "@")) return AreaInstruction{area, std::move(*parsed)};
  else return {};

  static const LazyRE2 section = {R"((?:of )?(?:当前节|本节|當前節|本節|\b(?:the )?(?:current|this) section\b)\s*(?:的\s*)?)"};
  static const LazyRE2 document = {R"((?:of )?(?:整个文档|整份文件|文档|文件|文檔|\b(?:the )?(?:document|file)\b)\s*(?:的\s*)?)"};
  static const LazyRE2 first = {R"((?:第一\s*[页頁]|首[页頁]|\bfirst[ -]page\b)\s*(?:的\s*)?)"};
  static const LazyRE2 even = {R"((?:偶数\s*[页頁]?|偶數\s*[页頁]?|\beven(?:[ -]pages?)?\b)\s*(?:的\s*)?)"};
  static const LazyRE2 all = {R"((?:所有|全部|\ball\b)\s*)"};
  if (RE2::Replace(&action, *section, "")) area.sections = QwenArea::Sections::kCurrent;
  else RE2::Replace(&action, *document, "");
  if (RE2::Replace(&action, *first, "")) {
    area.pages = QwenArea::Pages::kFirst;
    if (area.sections == QwenArea::Sections::kDocument) area.sections = QwenArea::Sections::kFirst;
  } else if (RE2::Replace(&action, *even, "")) area.pages = QwenArea::Pages::kEven;
  else if (RE2::Replace(&action, *all, "")) area.pages = QwenArea::Pages::kAll;
  return AreaInstruction{area, std::move(*parsed)};
}

}  // namespace

std::optional<std::string_view> QwenFormatTarget(std::string_view instruction,
                                                 std::string_view style_text) {
  std::string_view target;
  for (size_t pos = 0; pos < instruction.size();) {
    auto quote = QuoteAt(instruction.substr(pos), pos && IsWordByte(instruction[pos - 1]));
    if (!quote) { ++pos; continue; }
    if (!quote->consumed || quote->text.empty()) return std::nullopt;
    pos += quote->consumed;
    // A quoted style name is also legal, e.g. set the selection to "bold".
    if (quote->text == style_text) continue;
    if (!target.empty() && target != quote->text) return std::nullopt;
    target = quote->text;
  }
  return target;
}

const char* QwenArea::PartName() const {
  return part == Part::kPage ? "page" : part == Part::kHeader ? "header" : "footer";
}

const char* QwenArea::SectionName() const {
  return sections == Sections::kFirst ? "first" : sections == Sections::kCurrent ? "current" : "document";
}

const char* QwenArea::PagesName() const {
  switch (pages) {
    case Pages::kFirst: return "first";
    case Pages::kEven: return "even";
    case Pages::kAll: return "all";
    case Pages::kDefault: return "default";
  }
}

std::optional<QwenArea> FindQwenArea(std::string_view instruction) {
  auto parsed = ReadArea(instruction);
  return parsed ? std::optional(parsed->target) : std::nullopt;
}

const char* QwenAreaGrammarRoot(std::string_view instruction) {
  auto parsed = ReadArea(instruction);
  if (!parsed) return "area";
  const auto& action = parsed->words.action;
  if (Has(action, {"字体", "字體", "字号", "字號", "font", "磅"}) ||
      (Has(action, {"用", "使用"}) && action.find_first_of("0123456789") != action.npos))
    return "area-font";
  if (Has(action, {"加粗", "粗体", "粗體", "bold"})) return "area-bold";
  if (parsed->words.literals.size() == 2) return "area-replace";
  if (Has(action, {"改成", "改为", "修改成", "修改为", "设为", "设成", "設為", "設定為",
                   "改為", "set", "change"})) return "area-set";
  return "area";
}

bool MatchesQwenAreaInstruction(std::string_view instruction, std::string_view op,
                                std::string_view match, std::string_view text,
                                std::string_view family, std::string_view points) {
  auto parsed = ReadArea(instruction);
  if (!parsed) return false;
  auto& [action, literals] = parsed->words;
  const bool page = parsed->target.part == QwenArea::Part::kPage;
  static const LazyRE2 replace = {R"(\s*(?:(?:请|請)?\s*(?:把|将|將|在)?\s*@\s*(?:中|内|內|里|裡)?\s*(?:的)?\s*#\s*(?:修改成|修改为|改成|改为|改為|替换成|替换为|替換為|換成|换成)\s*#|(?:please )?replace # (?:with|by) # (?:in|on) (?:the )?@|(?:please )?replace # (?:in|on) (?:the )?@ with #)\s*)"};
  if (op == "replace")
    return !match.empty() && literals.size() == 2 && literals[0] == match && literals[1] == text &&
           RE2::FullMatch(action, *replace);
  if (page || !match.empty()) return false;
  if (op == "set") {
    if (literals.empty() && !text.empty() && Trim(instruction).ends_with(text)) {
      std::string lower(text);
      std::ranges::transform(lower, lower.begin(), LowerAscii);
      if (!action.ends_with(lower)) return false;
      action.replace(action.size() - lower.size(), lower.size(), "#");
    } else if (literals.size() != 1 || literals.front() != text) return false;
    static const LazyRE2 set = {R"(\s*(?:(?:请|請)?\s*(?:把|将|將)?\s*@\s*(?:统一|統一)?\s*(?:修改成|修改为|改成|改为|改為|设为|设置为|设成|設為|設定為|替换为)\s*#|(?:please )?(?:set|change) (?:the )?@ to #)\s*)"};
    return RE2::FullMatch(action, *set);
  }
  if (op == "bold") {
    static const LazyRE2 bold = {R"(\s*(?:(?:请|請)?\s*(?:把|将|將)?\s*@\s*(?:文字|文本)?\s*(?:设为|改为|改成|设置为|設為)?\s*(?:加\s*粗[体體]?|粗[体體])|(?:make|set) (?:the )?@ (?:to )?bold|bold (?:the )?@)\s*)"};
    return literals.empty() && RE2::FullMatch(action, *bold);
  }
  if (op != "font" || (family.empty() && points.empty())) return false;
  if (points.empty() && Has(action, {"字号", "字號", "磅", "pt", "points", "font size"})) return false;
  if (!family.empty()) {
    if (literals.size() == 1 && literals.front() == family) {
      action.replace(action.find('#'), 1, "~");
    } else {
      if (!literals.empty() || instruction.find(family) == instruction.npos) return false;
      std::string lower(family);
      std::ranges::transform(lower, lower.begin(), LowerAscii);
      const size_t pos = TermPosition(action, lower);
      if (pos == action.npos) return false;
      action.replace(pos, lower.size(), "~");
    }
  } else if (!literals.empty()) return false;
  if (!points.empty()) {
    const size_t pos = TermPosition(action, points);
    if (pos == action.npos) return false;
    action.replace(pos, points.size(), "%");
  }
  static const LazyRE2 font = {R"(\s*(?:(?:把|将|將)?\s*@\s*(?:的)?\s*(?:字体|字體|字号|字號)?\s*(?:改成|改为|设为|设置为|改為|設為|用|使用)?\s*(?:~\s*)?(?:(?:字号|字號)?\s*%\s*(?:磅|点|點|pt)?)?|(?:set|change) (?:the )?@ (?:font|font size|size) to (?:~\s*)?(?:%\s*(?:pt|points?)?)?)\s*)"};
  return RE2::FullMatch(action, *font);
}

bool MatchesQwenSheetInstruction(std::string_view instruction, std::string_view function,
                                 std::string_view first_cell, std::string_view last_cell,
                                 std::string_view target) {
  auto parsed = ReadInstruction(instruction);
  if (!parsed) return false;
  auto& s = parsed->action;
  // A trailing exclamation mark is punctuation; an interior one qualifies a sheet reference.
  while (s.ends_with('!') || s.ends_with("！"))
    s.resize(s.size() - (s.ends_with('!') ? 1 : std::string_view("！").size()));
  if (Has(s, {"另一", "跨表", "其他表", "其它表", "其他工作表", "另一張", "another sheet", "another worksheet",
              "!", "！", "非空", "空白", "去重", "不重复", "条件计数", "median", "中位数", "nonempty", "non-empty"}))
    return false;
  bool seen = false;
  auto matches = [&](std::string_view name, Terms terms) {
    if (!Has(s, terms)) return true;
    seen = true;
    return function == name;
  };
  if (!matches("SUM", {"求和", "总和", "總和", "合计", "合計", "加总", "相加", "之和", "的和", "sum", "total"}) ||
      !matches("AVERAGE", {"平均", "均值", "average", "mean"}) ||
      !matches("MIN", {"最小", "最低", "min", "minimum", "smallest", "lowest"}) ||
      !matches("MAX", {"最大", "最高", "max", "maximum", "largest", "highest"}) ||
      !matches("COUNT", {"数值个数", "数值的个数", "数字个数", "多少个数", "數值個數", "count"})) return false;
  std::erase(s, '$');
  return seen && AddressesMatch(s, first_cell, last_cell, target);
}

}  // namespace croffice
