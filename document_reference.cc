#include "crOffice/document_reference.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <tuple>
#include <utility>

#include "base/i18n/case_conversion.h"
#include "base/i18n/string_search.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "crOffice/engine/model.h"
#include "crOffice/office_document.h"
#include "crOffice/script/excel_range.h"
#include "crOffice/script/word_script.h"

namespace croffice {
namespace {
base::DictValue Error(const char* message) { return base::DictValue().Set("error", message); }

constexpr CellRange kEntireSheet{{1, 0}, {1048576, 16383}};

std::string Address(CellRange range) {
  return range.first.Name() + ":" + range.last.Name();
}

bool ValidOptions(const base::DictValue& options, std::initializer_list<std::string_view> names) {
  const auto* action = options.FindString("action");
  for (const auto [key, value] : options) {
    if (key == "action") continue;
    if (!std::ranges::contains(names, key)) return false;
    if (key == "limit" || key == "slide" || key == "level" || key == "chart" || key == "series" || key == "offset" ||
        key == "headingIndex" || key == "headerRow" || key == "startColumn" || key == "columnCount") {
      if (!value.is_int()) return false;
    } else if (key == "cursor") {
      if (!value.is_none() && !value.is_string()) return false;
    } else if (key == "caseSensitive") {
      if (!value.is_bool()) return false;
    } else if (key == "conditions") {
      if (!value.is_list()) return false;
    } else if (key == "metrics" || (key == "columns" && !(action && *action == "crossTab"))) {
      if (!value.is_list() || !std::ranges::all_of(value.GetList(), &base::Value::is_string)) return false;
    } else if (!value.is_string()) return false;
  }
  return true;
}

std::optional<size_t> Worksheet(const OfficeDocument& sheet, std::string_view name) {
  const auto title = base::UTF8ToUTF16(name);
  for (auto i : sheet.visible_sheets) if (sheet.sections[i] == title) return i;
  return {};
}

base::Value ContentRange(const OfficeDocument& doc, size_t sheet) {
  std::optional<CellRange> bounds;
  doc.VisitStoredSheetCells(sheet, kEntireSheet, [&](const Block& cell) {
    if (!HasExcelRowData(cell)) return true;
    CellAddress at{cell.row, cell.column};
    if (!bounds) bounds = CellRange{at, at};
    bounds->first.column = std::min(bounds->first.column, at.column);
    bounds->last.column = std::max(bounds->last.column, at.column);
    bounds->last.row = at.row;  // Stored cells are visited in row order.
    return true;
  });
  if (!bounds) return base::Value();
  const auto end = doc.SpillExtent(sheet);
  bounds->last.column = std::max(bounds->last.column, end.column);
  bounds->last.row = std::max(bounds->last.row, end.row);
  return base::Value(Address(*bounds));
}

std::optional<int> NamedColumn(const std::vector<std::u16string>& names, int first_column, const std::string& name, std::string& error) {
  if (name.empty()) {
    error = "Specify a nonempty column header.";
    return {};
  }
  const auto folded = base::i18n::FoldCase(base::UTF8ToUTF16(name));
  std::optional<int> index;
  for (size_t i = 0; i < names.size(); ++i) {
    if (base::i18n::FoldCase(names[i]) != folded) continue;
    if (index) {
      error = "Duplicate column header: " + name;
      return {};
    }
    index = first_column + static_cast<int>(i);
  }
  if (!index) error = "Unknown column header: " + name;
  return index;
}
}  // namespace

DocumentReference::DocumentReference(const OfficeDocument& doc, std::u16string name)
    : name_(std::move(name)), format_(doc.format) {
  if (format_ == "xlsx") {
    sheet_ = doc.SheetScriptSnapshot();
    for (auto sheet : sheet_->visible_sheets) {
      for (const auto& drawing : sheet_->worksheet_styles[sheet].drawings) {
        if (drawing.picture.chart)
          charts_.push_back({drawing.picture.chart, sheet,
                             drawing.two_cell || !drawing.fixed_origin ? drawing.from.cell.Name() : std::string()});
      }
    }
    return;
  }
  const bool slides = format_ == "pptx";
  pages_.resize(slides ? doc.sections.size() : 1);
  if (slides) {
    slide_package_ = doc.snapshot;
    for (const auto& [section, objects] : doc.slide_geometry)
      for (const auto& object : objects)
        if (object.chart) charts_.push_back({object.chart, section, {}, object.shape});
  }
  std::map<std::tuple<uint64_t, size_t, int>, int> table_numbers;
  std::map<size_t, std::pair<int, int>> merge_origins;
  std::vector<size_t> open_headings;
  for (const auto& block : doc.blocks) {
    const size_t page = slides ? block.section : 0;
    if (page >= pages_.size() || (!slides && block.endnote_paragraph)) continue;
    if (!slides && !block.floating_text) {
      for (const auto& image : block.pictures)
        if (image.chart) charts_.push_back({image.chart, pages_.front().size(), {}});
      for (const auto& object : block.floating_pictures)
        if (object.image.chart) charts_.push_back({object.image.chart, pages_.front().size(), {}});
    }
    auto text = block.Text();
    if (slides && text.empty()) continue;
    int table = -1;
    if (!slides && (block.table_id >= 0 || block.inserted_table)) {
      const auto key = std::tuple{block.inserted_table, block.formula_table, block.table_id};
      auto [it, added] = table_numbers.try_emplace(key, table_numbers.size() + 1);
      table = it->second;
      if (added) tables_.push_back({static_cast<int>(pages_[page].size()),
                                   open_headings.empty() ? -1 : static_cast<int>(open_headings.back()), 0, 0, {}});
      auto& grid = tables_[table - 1];
      const int row = block.inserted_table ? block.row : block.formula_row - 1;
      if (row >= 0 && block.column >= 0) {
        const int span = std::max(1, block.grid_span);
        grid.rows = std::max(grid.rows, row + 1);
        grid.columns = std::max({grid.columns, block.column + span, block.table_columns});
        if (!block.merge_anchor) {
          auto& cell = grid.cells[{row, block.column}];
          cell.column_span = span;
          cell.paragraphs.push_back(pages_[page].size());
          if (block.merge_end_row > block.row) merge_origins[block.source_index] = {table, row};
        } else if (auto origin = merge_origins.find(*block.merge_anchor);
                   origin != merge_origins.end() && origin->second.first == table) {
          const int anchor_row = origin->second.second;
          auto anchor = grid.cells.find({anchor_row, block.column});
          if (anchor != grid.cells.end()) {
            auto& cell = anchor->second;
            cell.row_span = std::max(cell.row_span, row - anchor_row + 1);
            if (!text.empty()) cell.paragraphs.push_back(pages_[page].size());
          }
        }
      }
    }
    bool title = false;
    if (slides) {
      const auto shape = doc.slide_shapes.find(block.shape);
      title = shape != doc.slide_shapes.end() && shape->second.title;
    }
    pages_[page].push_back({std::move(text), table, block.inserted_table ? block.row + 1 : block.formula_row,
                            block.column + 1, block.body_paragraph && block.outline >= 0 && block.outline < 9 ? block.outline + 1 : 0, title});
    if (!slides && pages_[page].back().heading) {
      auto& paragraphs = pages_[page];
      const auto index = paragraphs.size() - 1;
      while (!open_headings.empty() && paragraphs[open_headings.back()].heading >= paragraphs[index].heading) {
        paragraphs[open_headings.back()].section_end = index;
        open_headings.pop_back();
      }
      open_headings.push_back(index);
    }
  }
  for (size_t index : open_headings) pages_.front()[index].section_end = pages_.front().size();
}
DocumentReference::~DocumentReference() = default;

base::DictValue DocumentReference::Describe() const {
  auto info = base::DictValue().Set("name", name_).Set("format", format_);
  if (sheet_) {
    base::ListValue names;
    for (auto i : sheet_->visible_sheets) names.Append(sheet_->sections.at(i));
    info.Set("worksheets", std::move(names));
  } else if (format_ == "pptx") info.Set("slideCount", static_cast<int>(pages_.size()));
  else {
    info.Set("paragraphCount", static_cast<int>(pages_.front().size()));
  }
  info.Set("chartCount", static_cast<int>(charts_.size()));
  return info;
}

base::DictValue DocumentReference::Read(const base::DictValue& options) const {
  if (options.contains("action")) {
    const auto* action = options.FindString("action");
    if (!action) return Error("Expected a reference action name.");
    if (*action == "getCharts") return ListCharts(options);
    if (*action == "getTables" && format_ == "docx") return ListTables(options);
    if (*action == "readTableMatrix" && format_ == "docx") return ReadTableMatrix(options);
    if (*action == "readSection" && format_ == "docx") return ReadSection(options);
    if (*action == "readChart") return ReadChart(options);
    if (*action == "getOutline") return Outline(options);
    if (*action == "findText") return FindText(options);
    if (*action == "readRange" && sheet_) return SheetRange(options, true);
    if ((*action == "readTable" || *action == "groupBy" || *action == "queryRows" || *action == "crossTab") && sheet_)
      return TableQuery(options, *action);
    return Error("Unsupported reference action for this document format.");
  }
  for (const auto [key, value] : options) {
    if (sheet_ && (key == "worksheet" || key == "range") && value.is_string()) continue;
    if (!sheet_ && value.is_int() && (key == "offset" || key == "character" || key == "limit" ||
                                     (key == "slide" && format_ == "pptx"))) continue;
    return Error("Invalid read option for this document format.");
  }
  if (sheet_) return SheetRange(options, false);
  return ReadParagraphs(options, 16384);
}

base::DictValue DocumentReference::ReadParagraphs(const base::DictValue& options, size_t budget, size_t end) const {
  const int slide = options.FindInt("slide").value_or(1);
  const int offset = options.FindInt("offset").value_or(0);
  const int limit = options.FindInt("limit").value_or(40);
  int character = options.FindInt("character").value_or(0);
  if (slide < 1 || size_t(slide) > pages_.size() || offset < 0 || limit < 1 || limit > 100 || character < 0)
    return Error("Invalid slide or paragraph bounds.");
  const auto& paragraphs = pages_[slide - 1];
  end = std::min(end, paragraphs.size());
  size_t at = offset;
  if (at > end || (character && (at == end || size_t(character) > paragraphs[at].text.size())))
    return Error("Paragraph offset exceeds the captured content.");
  base::ListValue rows;
  while (at < end && rows.size() < size_t(limit) && budget) {
    const auto& p = paragraphs[at];
    auto chunk = std::u16string_view(p.text).substr(character, budget);
    if (!chunk.empty() && chunk.back() >= 0xd800 && chunk.back() <= 0xdbff && character + chunk.size() < p.text.size())
      chunk.remove_suffix(1);
    auto item = base::DictValue().Set("index", static_cast<int>(at)).Set("text", chunk);
    if (p.table >= 0) {
      item.Set("table", p.table);
      item.Set("row", p.row);
      item.Set("column", p.column);
    }
    if (p.title) item.Set("title", true);
    if (p.heading) item.Set("level", p.heading);
    rows.Append(std::move(item));
    budget -= chunk.size();
    character += chunk.size();
    if (size_t(character) < p.text.size()) break;
    character = 0;
    ++at;
  }
  auto result = base::DictValue().Set("paragraphs", std::move(rows));
  if (at < end) {
    result.Set("nextOffset", static_cast<int>(at));
    result.Set("nextCharacter", character);
  }
  return result;
}

base::DictValue DocumentReference::ReadSection(const base::DictValue& options) const {
  if (!ValidOptions(options, {"headingIndex", "cursor", "limit"})) return Error("Invalid section options.");
  const auto& paragraphs = pages_.front();
  const int heading = options.FindInt("headingIndex").value_or(-1);
  if (heading < 0 || static_cast<size_t>(heading) >= paragraphs.size() || !paragraphs[heading].heading)
    return Error("Choose a heading index from getOutline.");
  int offset = heading, character = 0;
  if (const auto* cursor = options.FindString("cursor")) {
    const std::string_view token(*cursor);
    const auto prefix = base::NumberToString(heading) + "/";
    const auto slash = token.rfind('/');
    if (!token.starts_with(prefix) || slash < prefix.size() ||
        !base::StringToInt(token.substr(prefix.size(), slash - prefix.size()), &offset) ||
        !base::StringToInt(token.substr(slash + 1), &character) || offset < heading || character < 0)
      return Error("Invalid section cursor.");
  }
  const size_t end = paragraphs[heading].section_end;
  if (static_cast<size_t>(offset) >= end) return Error("Cursor is outside this section.");
  auto out = ReadParagraphs(base::DictValue().Set("offset", offset).Set("character", character)
      .Set("limit", options.FindInt("limit").value_or(40)), 16384, end);
  if (out.contains("error")) return out;
  const auto next = out.FindInt("nextOffset");
  out.Set("nextCursor", next ? base::Value(base::NumberToString(heading) + "/" + base::NumberToString(*next) +
      "/" + base::NumberToString(out.FindInt("nextCharacter").value_or(0))) : base::Value());
  out.Remove("nextOffset");
  out.Remove("nextCharacter");
  return out;
}

const OfficeChart& DocumentReference::ResolvedChart(size_t index) const {
  if (!sheet_) return *charts_[index].data;
  if (resolved_index_ != index) {
    resolved_chart_ = std::make_unique<OfficeChart>(sheet_->ResolveSheetChart(*charts_[index].data));
    resolved_index_ = index;
  }
  return *resolved_chart_;
}

base::DictValue DocumentReference::ListTables(const base::DictValue& options) const {
  if (!ValidOptions(options, {"headingIndex", "cursor", "limit"})) return Error("Invalid Word table list options.");
  const auto& paragraphs = pages_.front();
  const auto heading = options.FindInt("headingIndex");
  if (heading && (*heading < 0 || static_cast<size_t>(*heading) >= paragraphs.size() || !paragraphs[*heading].heading))
    return Error("Choose a heading index from getOutline.");
  size_t i = 0;
  const int limit = options.FindInt("limit").value_or(32);
  if (const auto* cursor = options.FindString("cursor"); cursor && !base::StringToSizeT(*cursor, &i))
    return Error("Invalid Word table list cursor.");
  if (i > tables_.size() || limit < 1 || limit > 100) return Error("Invalid Word table list bounds.");
  base::ListValue list;
  for (; i < tables_.size(); ++i) {
    const auto& table = tables_[i];
    if (heading && table.first_paragraph < *heading) continue;
    if (heading && static_cast<size_t>(table.first_paragraph) >= paragraphs[*heading].section_end) break;
    if (list.size() == static_cast<size_t>(limit)) break;
    auto item = base::DictValue().Set("id", "table:" + base::NumberToString(i + 1))
        .Set("index", table.first_paragraph).Set("rowCount", table.rows).Set("columnCount", table.columns);
    if (table.heading >= 0) {
      item.Set("headingIndex", table.heading);
      item.Set("heading", paragraphs[table.heading].text);
    }
    list.Append(std::move(item));
  }
  const bool more = i < tables_.size() && (!heading || static_cast<size_t>(tables_[i].first_paragraph) < paragraphs[*heading].section_end);
  return base::DictValue().Set("tables", std::move(list)).Set("nextCursor", more ? base::Value(base::NumberToString(i)) : base::Value());
}

base::DictValue DocumentReference::ReadTableMatrix(const base::DictValue& options) const {
  if (!ValidOptions(options, {"id", "cursor", "limit", "startColumn", "columnCount"})) return Error("Invalid Word table matrix options.");
  const auto* id = options.FindString("id");
  size_t ordinal;
  if (!id || !id->starts_with("table:") || !base::StringToSizeT(std::string_view(*id).substr(6), &ordinal) ||
      !ordinal || ordinal > tables_.size()) return Error("Choose a table id from getTables.");
  const auto& table = tables_[ordinal - 1];
  int row = 0;
  if (const auto* cursor = options.FindString("cursor")) {
    const std::string prefix = *id + "/";
    if (!cursor->starts_with(prefix) || !base::StringToInt(std::string_view(*cursor).substr(prefix.size()), &row) ||
        row < 0 || row >= table.rows) return Error("Invalid Word table matrix cursor.");
  }
  const int start = options.FindInt("startColumn").value_or(0);
  if (start < 0 || start >= table.columns) return Error("Column offset outside the table.");
  const int width = options.FindInt("columnCount").value_or(table.columns - start);
  if (width <= 0 || width > table.columns - start || width > 1024) return Error("Select up to 1024 table columns.");
  const int limit = options.FindInt("limit").value_or(std::min(32, 1024 / width));
  if (limit < 1 || limit > 1024 / width) return Error("Select up to 1024 table positions per page.");
  const int start_row = row;
  size_t units = 0;
  base::ListValue matrix;
  for (; row < table.rows && row - start_row < limit; ++row) {
    base::ListValue line;
    bool fits = true;
    for (int col = start; col < start + width; ++col) {
      auto it = table.cells.find({row, col});
      if (it == table.cells.end()) {
        line.Append(base::Value());
        continue;
      }
      const auto& cell = it->second;
      base::ListValue content;
      for (size_t index : cell.paragraphs) {
        const auto& text = pages_.front()[index].text;
        units += text.size() + 1;
        if (units > 65536) { fits = false; break; }
        content.Append(text);
      }
      if (!fits) {
        if (matrix.empty()) return base::DictValue().Set("error",
            "Row exceeds the text budget. Select fewer columns or read paragraphs starting at index " +
            base::NumberToString(cell.paragraphs.front()) + ".");
        break;
      }
      line.Append(base::DictValue().Set("paragraphs", std::move(content)).Set("rowSpan", cell.row_span)
          .Set("columnSpan", cell.column_span));
    }
    if (!fits) break;
    matrix.Append(std::move(line));
  }
  return base::DictValue().Set("startRow", start_row).Set("startColumn", start).Set("matrix", std::move(matrix))
      .Set("nextCursor", row < table.rows ? base::Value(*id + "/" + base::NumberToString(row)) : base::Value());
}

base::DictValue DocumentReference::ListCharts(const base::DictValue& options) const {
  if (!ValidOptions(options, {"cursor", "limit"})) return Error("Invalid chart list options.");
  size_t start = 0;
  if (auto* token = options.FindString("cursor"); token && !base::StringToSizeT(*token, &start))
    return Error("Invalid chart list cursor.");
  const int limit = options.FindInt("limit").value_or(32);
  if (limit < 1 || limit > 100 || start > charts_.size()) return Error("Invalid chart list bounds.");
  base::ListValue items;
  const size_t end = std::min(start + limit, charts_.size());
  for (size_t i = start; i < end; ++i) {
    const auto& location = charts_[i];
    const auto& source = *location.data;
    const auto& chart = sheet_ && (source.title_source || source.automatic_title) ? ResolvedChart(i) : source;
    auto item = base::DictValue().Set("id", "chart:" + base::NumberToString(i + 1))
        .Set("title", chart.title).Set("type", chart.chart_type.empty() ? "other" : chart.chart_type);
    if (sheet_) {
      item.Set("worksheet", sheet_->sections[location.location]);
      if (!location.anchor.empty()) item.Set("anchor", location.anchor);
    } else if (format_ == "pptx") {
      item.Set("slide", static_cast<int>(location.location + 1));
      item.Set("shape", location.shape);
    } else item.Set("index", static_cast<int>(location.location));
    items.Append(std::move(item));
  }
  return base::DictValue().Set("charts", std::move(items))
      .Set("nextCursor", end < charts_.size() ? base::Value(base::NumberToString(end)) : base::Value());
}

base::DictValue DocumentReference::ReadChart(const base::DictValue& options) const {
  if (!ValidOptions(options, {"chart", "id", "series", "offset", "limit"})) return Error("Invalid chart options.");
  int chart = options.FindInt("chart").value_or(0);
  if (const auto* id = options.FindString("id")) {
    const std::string_view token(*id);
    if (options.contains("chart") || !token.starts_with("chart:") || !base::StringToInt(token.substr(6), &chart))
      return Error("Specify one chart id from getCharts.");
  }
  const int series = options.FindInt("series").value_or(1);
  const int offset = options.FindInt("offset").value_or(0);
  const int limit = options.FindInt("limit").value_or(32);
  if (chart < 1 || static_cast<size_t>(chart) > charts_.size() || series < 1 || offset < 0 || limit < 1 || limit > 100)
    return Error("Invalid chart, series or point bounds.");
  const auto& source = ResolvedChart(chart - 1);
  if (static_cast<size_t>(series) > std::max<size_t>(1, source.series.size())) return Error("Unknown chart series.");
  const auto* data = source.series.empty() ? nullptr : &source.series[series - 1];
  if (slide_package_ && data && book_part_ != source.embedded_workbook) {
    book_part_ = source.embedded_workbook;
    chart_book_ = book_part_.empty() ? nullptr : OfficeDocument::OpenChartWorkbook(slide_package_, book_part_);
  }
  auto embedded = [&](const std::string& formula) -> OfficeChart::Reference {
    if (!chart_book_ || formula.empty()) return {};
    auto ref = ooxml::ChartSourceRange(formula, *chart_book_, 0);
    return ref && ref->sheet < chart_book_->worksheet_styles.size() ? ref : std::nullopt;
  };
  const auto values = data ? embedded(data->embedded_value_formula) : std::nullopt;
  const auto labels = data ? embedded(data->embedded_category_formula) : std::nullopt;
  const auto name = data ? embedded(data->embedded_name_formula) : std::nullopt;
  const size_t total = std::max(labels ? size_t(labels->cells.CellCount()) : source.categories.size(),
      values ? size_t(values->cells.CellCount()) : data ? data->values.size() : size_t{0});
  if (static_cast<size_t>(offset) > total) return Error("Chart offset exceeds the number of points.");
  // Titles and labels are previews; keep even pathological imported strings bounded.
  auto label = [](std::u16string_view text) {
    auto prefix = text.substr(0, 256);
    if (prefix.size() < text.size() && prefix.back() >= 0xd800 && prefix.back() <= 0xdbff) prefix.remove_suffix(1);
    return prefix;
  };
  auto out = base::DictValue().Set("chart", chart).Set("title", label(source.title)).Set("series", series)
      .Set("seriesCount", static_cast<int>(source.series.size())).Set("pointCount", static_cast<int>(total))
      .Set("seriesName", data ? label(data->name) : std::u16string_view());
  const size_t end = std::min(total, static_cast<size_t>(offset) + limit);
  base::ListValue points;
  for (size_t at = offset; at < end; ++at) {
    const auto n = !values && data && at < data->values.size() ? data->values[at] : std::nullopt;
    points.Append(base::DictValue().Set("index", static_cast<int>(at))
        .Set("category", !labels && at < source.categories.size() ? base::Value(label(source.categories[at])) : base::Value())
        .Set("value", n && std::isfinite(*n) ? base::Value(*n) : base::Value()));
  }
  // Read only this page of an embedded worksheet, retaining caches for unbound series.
  auto visit = [&](const OfficeChart::Reference& ref, bool numeric) {
    if (!ref || end <= static_cast<size_t>(offset)) return true;
    const int last = static_cast<int>(std::min(end, size_t(ref->cells.CellCount()))) - 1;
    if (last < offset) return true;
    return chart_book_->VisitSheetCells(ref->sheet, {ref->cells.AddressAt(offset), ref->cells.AddressAt(last)}, [&](const Block& cell) {
      const size_t i = cell.row - ref->cells.first.row + cell.column - ref->cells.first.column - offset;
      auto& point = points[i].GetDict();
      if (numeric) {
        const auto value = ExcelKeyValue(*chart_book_, cell);
        if (value && std::holds_alternative<double>(*value)) point.Set("value", std::get<double>(*value));
      } else point.Set("category", label(chart_book_->CellDisplay(cell, nullptr, chart_book_->CalculatedValue(cell))));
      return true;
    });
  };
  if (!visit(values, true) || !visit(labels, false)) return Error("Could not read the embedded chart range.");
  if (name && !chart_book_->VisitSheetCells(name->sheet, {name->cells.first, name->cells.first}, [&](const Block& cell) {
        out.Set("seriesName", label(chart_book_->CellDisplay(cell, nullptr, chart_book_->CalculatedValue(cell))));
        return true;
      })) return Error("Could not read the chart series name.");
  out.Set("points", std::move(points));
  if (end < total) out.Set("nextOffset", static_cast<int>(end));
  return out;
}

base::DictValue DocumentReference::NextPreview(PreviewCursor& cursor) const {
  base::DictValue out;
  if (sheet_) {
    // Arbitrary ranges are available through the SDK, including on old threads.
    if (!sheet_->visible_sheets.empty())
      out = Read(base::DictValue().Set("worksheet", sheet_->sections[sheet_->visible_sheets.front()]).Set("range", "A1:H12"));
    out.Set("hasMore", false);
    return out;
  }
  if (static_cast<size_t>(cursor.chart) <= charts_.size()) {
    auto chunk = ReadChart(base::DictValue().Set("chart", cursor.chart).Set("series", cursor.series)
        .Set("offset", cursor.point).Set("limit", 12));
    if (auto next = chunk.FindInt("nextOffset")) cursor.point = *next;
    else {
      cursor.point = 0;
      if (++cursor.series > chunk.FindInt("seriesCount").value_or(0)) {
        ++cursor.chart;
        cursor.series = 1;
      }
    }
    out.Set("chartData", std::move(chunk));
  }
  if (static_cast<size_t>(cursor.slide) <= pages_.size()) {
    auto page = ReadParagraphs(base::DictValue().Set("slide", cursor.slide).Set("offset", cursor.paragraph)
        .Set("character", cursor.character).Set("limit", 32), 2048);
    if (format_ == "pptx") out.Set("slide", cursor.slide);
    out.Set("startCharacter", cursor.character);
    if (auto next = page.FindInt("nextOffset")) {
      cursor.paragraph = *next;
      cursor.character = page.FindInt("nextCharacter").value_or(0);
    } else {
      ++cursor.slide;
      cursor.paragraph = cursor.character = 0;
    }
    out.Set("paragraphs", std::move(*page.Extract("paragraphs")));
  }
  out.Set("hasMore", static_cast<size_t>(cursor.slide) <= pages_.size() || static_cast<size_t>(cursor.chart) <= charts_.size());
  return out;
}

base::DictValue DocumentReference::Outline(const base::DictValue& options) const {
  if (!ValidOptions(options, {"level", "limit", "cursor"}))
    return Error("Invalid outline options.");
  const int level = options.FindInt("level").value_or(0);
  const int limit = options.FindInt("limit").value_or(64);
  int cursor = 0;
  if (auto* token = options.FindString("cursor"); token && !base::StringToInt(*token, &cursor))
    return Error("Invalid outline cursor.");
  if (limit < 1 || limit > 256 || cursor < 0 || level < 0 || level > 9 ||
      (options.contains("level") && format_ != "docx")) return Error("Invalid outline bounds or heading level.");
  base::ListValue entries;
  int position = 0;
  bool more = false;
  auto include = [&] {
    if (position++ < cursor) return false;
    if (entries.size() < static_cast<size_t>(limit)) return true;
    more = true;
    return false;
  };
  if (sheet_) {
    for (const auto sheet : sheet_->visible_sheets) {
      if (include()) entries.Append(base::DictValue().Set("kind", "worksheet").Set("worksheet", sheet_->sections[sheet])
          .Set("usedRange", ContentRange(*sheet_, sheet)));
      if (more) break;
      for (const auto& [id, table] : sheet_->sheet_tables) {
        if (table.sheet != sheet) continue;
        if (include()) {
          base::ListValue columns;
          for (const auto& name : table.column_names) columns.Append(name);
          auto data = table.range;
          data.first.row += table.headers;
          data.last.row -= table.totals;
          entries.Append(base::DictValue().Set("kind", "table").Set("worksheet", sheet_->sections[sheet])
              .Set("name", table.display_name).Set("range", Address(table.range))
              .Set("dataRange", data.IsValid() ? base::Value(Address(data)) : base::Value()).Set("columns", std::move(columns)));
        }
        if (more) break;
      }
      if (more) break;
    }
  } else if (format_ == "pptx") {
    for (size_t i = 0; i < pages_.size() && !more; ++i) {
      if (!include()) continue;
      std::u16string title;
      for (const auto& p : pages_[i]) {
        if (!p.title) continue;
        if (!title.empty()) title += u"\n";
        title += p.text;
      }
      entries.Append(base::DictValue().Set("kind", "slide").Set("slide", static_cast<int>(i + 1)).Set("title", title));
    }
  } else {
    for (size_t i = 0; i < pages_.front().size() && !more; ++i) {
      const auto& p = pages_.front()[i];
      if (!p.heading || (level && level != p.heading) || !include()) continue;
      entries.Append(base::DictValue().Set("kind", "heading").Set("index", static_cast<int>(i))
                         .Set("level", p.heading).Set("text", p.text));
    }
  }
  return base::DictValue().Set("entries", std::move(entries))
      .Set("nextCursor", more ? base::Value(base::NumberToString(position - 1)) : base::Value());
}

base::DictValue DocumentReference::FindText(const base::DictValue& options) const {
  if (!ValidOptions(options, {"text", "worksheet", "slide", "cursor", "limit", "caseSensitive"}) ||
      (options.contains("slide") && format_ != "pptx") ||
      (options.contains("worksheet") && !sheet_)) return Error("Invalid text search options.");
  const auto* query = options.FindString("text");
  const auto needle = query ? base::UTF8ToUTF16(*query) : std::u16string();
  const int limit = options.FindInt("limit").value_or(32);
  if (needle.empty() || needle.size() > 256 || limit < 1 || limit > 100)
    return Error("Specify 1 to 256 UTF-16 units of text and a limit between 1 and 100.");
  size_t first = 0, end = sheet_ ? sheet_->visible_sheets.size() : pages_.size();
  if (auto slide = options.FindInt("slide")) {
    if (*slide < 1 || static_cast<size_t>(*slide) > end) return Error("Unknown slide.");
    first = *slide - 1;
    end = first + 1;
  }
  if (auto* name = options.FindString("worksheet")) {
    const auto sheet = Worksheet(*sheet_, *name);
    if (!sheet) return Error("Unknown visible worksheet.");
    first = std::ranges::find(sheet_->visible_sheets, *sheet) - sheet_->visible_sheets.begin();
    end = first + 1;
  }
  size_t paragraph = 0, character = 0;
  CellAddress start_cell;
  if (const auto* cursor = options.FindString("cursor")) {
    const std::string_view token(*cursor);
    const auto slash = token.find('/');
    const auto last = token.rfind('/');
    size_t part;
    if (slash == token.npos || slash == last || !base::StringToSizeT(token.substr(0, slash), &part) ||
        part < first || part >= end || !base::StringToSizeT(token.substr(last + 1), &character))
      return Error("Invalid search cursor.");
    first = part;
    const auto location = token.substr(slash + 1, last - slash - 1);
    if (sheet_) {
      auto cell = CellAddress::Parse(location);
      if (!cell) return Error("Invalid cell in search cursor.");
      start_cell = *cell;
    } else if (!base::StringToSizeT(location, &paragraph) || paragraph >= pages_[first].size()) {
      return Error("Invalid paragraph in search cursor.");
    }
  }
  const bool exact = options.FindBool("caseSensitive").value_or(true);
  std::optional<base::i18n::FixedPatternStringSearch> folded;
  if (!exact) folded.emplace(needle, false);
  base::ListValue matches;
  std::optional<std::string> next;
  size_t scanned = 0;
  auto search = [&](std::u16string_view text, size_t part, size_t index, CellAddress cell) {
    auto pause = [&](size_t offset) {
      next = base::NumberToString(part) + "/" + (sheet_ ? cell.Name() : base::NumberToString(index))
          + "/" + base::NumberToString(offset);
      return false;
    };
    size_t at = std::exchange(character, 0);
    if (++scanned > 8192 || matches.size() == static_cast<size_t>(limit)) return pause(at);
    while (at < text.size()) {
      size_t offset, length = needle.size();
      if (exact) {
        offset = text.find(needle, at);
        if (offset == text.npos) break;
      } else {
        if (!folded->Search(text.substr(at), &offset, &length, true) || !length) break;
        offset += at;
      }
      if (matches.size() == static_cast<size_t>(limit)) return pause(offset);
      const size_t finish = offset + length;
      size_t left = offset > 48 ? offset - 48 : 0;
      size_t right = std::min(text.size(), finish + 48);
      if (left && text[left] >= 0xdc00 && text[left] <= 0xdfff) --left;
      if (right < text.size() && text[right] >= 0xdc00 && text[right] <= 0xdfff) ++right;
      auto hit = base::DictValue().Set("text", text.substr(offset, length)).Set("context", text.substr(left, right - left))
          .Set("start", static_cast<int>(offset)).Set("end", static_cast<int>(finish));
      if (sheet_) {
        hit.Set("worksheet", sheet_->sections[sheet_->visible_sheets[part]]);
        hit.Set("address", cell.Name());
      } else {
        hit.Set("index", static_cast<int>(index));
        if (format_ == "pptx") hit.Set("slide", static_cast<int>(part + 1));
      }
      matches.Append(std::move(hit));
      at = finish;
    }
    return true;
  };
  for (size_t part = first; part < end && !next; ++part) {
    if (sheet_) {
      const auto sheet = sheet_->visible_sheets[part];
      CellRange range = kEntireSheet;
      range.first.row = start_cell.row;
      const bool complete = sheet_->VisitSheetCells(sheet, range, [&](const Block& cell) {
        CellAddress at{cell.row, cell.column};
        if (at < start_cell) return true;
        return search(SheetDisplayText(*sheet_, cell, sheet_->CalculatedValue(cell)), part, 0, at);
      });
      if (!complete && !next) return Error("Could not search the worksheet.");
      start_cell = {};
    } else {
      for (; paragraph < pages_[part].size(); ++paragraph)
        if (!search(pages_[part][paragraph].text, part, paragraph, {})) break;
      paragraph = 0;
    }
  }
  return base::DictValue().Set("matches", std::move(matches)).Set("nextCursor", next ? base::Value(*next) : base::Value());
}

base::DictValue DocumentReference::SheetRange(const base::DictValue& options, bool typed) const {
  if (!ValidOptions(options, {"worksheet", "range"})) return Error("Invalid worksheet range options.");
  const auto* name = options.FindString("worksheet");
  const auto* address = options.FindString("range");
  if (!typed && !name && !address) return Describe();
  const auto range = address ? CellRange::Parse(*address) : std::nullopt;
  if (!name || !range || !range->IsValid() || range->CellCount() > 1024)
    return Error("Specify a worksheet and an A1 range of up to 1024 cells.");
  const auto sheet = Worksheet(*sheet_, *name);
  if (!sheet) return Error("Unknown visible worksheet.");
  base::ListValue cells;
  size_t units = 0;
  auto fill_blanks = [&](int stop) {
    while (static_cast<int>(cells.size()) < stop) {
      const auto at = range->AddressAt(static_cast<int>(cells.size()));
      cells.Append(base::DictValue().Set("address", at.Name()).Set("text", "").Set("type", "blank").Set("value", base::Value()));
    }
  };
  if (!sheet_->VisitSheetCells(*sheet, *range, [&](const Block& cell) {
    const auto calculated = sheet_->CalculatedValue(cell);
    auto display = SheetDisplayText(*sheet_, cell, calculated);
    const auto formula = sheet_->FormulaTooltip(cell);
    units += display.size() + formula.size();
    auto item = base::DictValue().Set("address", CellAddress{cell.row, cell.column}.Name()).Set("text", display);
    if (!formula.empty()) item.Set("formula", formula);
    if (typed) {
      fill_blanks((cell.row - range->first.row) * range->Width() + cell.column - range->first.column);
      const auto scalar = sheet_->ScalarValue(cell, calculated);
      const char* type = "blank";
      base::Value raw;
      if (scalar) {
        if (const auto* number = std::get_if<double>(&scalar->value)) {
          type = "number";
          raw = base::Value(*number);
        } else if (const auto* text = std::get_if<std::u16string>(&scalar->value)) {
          if (HasExcelRowData(cell) || calculated) {
            type = "string";
            raw = base::Value(*text);
            units += text->size();
          }
        } else if (const auto* flag = std::get_if<bool>(&scalar->value)) {
          type = "boolean";
          raw = base::Value(*flag);
        } else {
          type = "error";
          raw = base::Value(std::get<std::string>(scalar->value));
        }
      } else if (cell.HasStoredFormula() || sheet_->EnteredFormula(cell)) {
        type = "unavailable";
      }
      item.Set("type", type);
      item.Set("value", std::move(raw));
    }
    if (units > (typed ? 131072u : 65536u)) return false;
    cells.Append(std::move(item));
    return true;
  })) return Error("Could not read this range. Request a smaller range.");
  if (typed) fill_blanks(static_cast<int>(range->CellCount()));
  return base::DictValue().Set("worksheet", *name).Set("range", *address).Set("cells", std::move(cells));
}

base::DictValue DocumentReference::TableQuery(const base::DictValue& options, std::string_view action) const {
  const bool group = action == "groupBy";
  const bool cross = action == "crossTab";
  const bool query = action == "queryRows";
  const bool ordinary = !options.contains("table");
  if (options.contains("table") && (options.contains("worksheet") || options.contains("range") || options.contains("headerRow")))
    return Error("Choose either a named table or a worksheet range.");
  const bool valid = group ? ValidOptions(options, {"table", "worksheet", "range", "headerRow", "by", "column", "metrics"}) :
      cross ? ValidOptions(options, {"table", "worksheet", "range", "headerRow", "rows", "columns", "metric", "value", "conditions"}) :
      query ? ValidOptions(options, {"table", "worksheet", "range", "headerRow", "columns", "conditions", "limit", "cursor"}) :
              ValidOptions(options, {"table", "columns", "limit", "cursor"});
  if (!valid) return Error("Invalid options for this Excel query.");
  if (ordinary && action == "readTable") return Error("Specify a formal Excel table name from getOutline.");
  size_t sheet = 0;
  CellRange range, data;
  std::optional<std::vector<std::u16string>> range_headers;
  const std::vector<std::u16string>* headers = nullptr;
  if (ordinary) {
    const auto* name = options.FindString("worksheet");
    const auto* a1 = options.FindString("range");
    const auto selected = name ? Worksheet(*sheet_, *name) : std::nullopt;
    const auto bounds = a1 ? CellRange::Parse(*a1) : std::nullopt;
    if (!selected || !bounds || !bounds->IsValid()) return Error("Specify a visible worksheet and a valid A1 range.");
    sheet = *selected;
    range = data = *bounds;
    const int header = options.FindInt("headerRow").value_or(range.first.row);
    if (header < range.first.row || header > range.last.row) return Error("Header row is outside the range.");
    range_headers = ReadExcelHeaders(*sheet_, sheet, {{header, range.first.column}, {header, range.last.column}});
    if (!range_headers) return Error("Cannot read headers.");
    headers = &*range_headers;
    data.first.row = header + 1;
  } else {
    const auto* name = options.FindString("table");
    if (!name || name->empty()) return Error("Specify a formal Excel table name from getOutline.");
    const auto folded = base::i18n::FoldCase(base::UTF8ToUTF16(*name));
    for (const auto& [id, table] : sheet_->sheet_tables) {
      if (!std::ranges::contains(sheet_->visible_sheets, table.sheet) ||
          base::i18n::FoldCase(table.display_name) != folded) continue;
      if (headers) return Error("Ambiguous table name.");
      sheet = table.sheet;
      range = data = table.range;
      data.first.row += table.headers;
      data.last.row -= table.totals;
      headers = &table.column_names;
    }
    if (!headers) return Error("Unknown visible Excel table.");
  }
  std::string error;
  auto column_index = [&](const std::string& name) {
    return NamedColumn(*headers, range.first.column, name, error);
  };
  base::ListValue conditions;
  if (const auto* terms = options.FindList("conditions")) {
    if (terms->size() > 32) return Error("Specify at most 32 filter conditions.");
    for (const auto& term : *terms) {
      const auto* condition = term.GetIfDict();
      const auto* name = condition ? condition->FindString("column") : nullptr;
      const auto* raw = condition ? condition->Find("value") : nullptr;
      if (!name || !raw || condition->size() != (condition->contains("op") ? 3u : 2u))
        return Error("Specify a condition with column, value and optional op.");
      const auto* comparison = condition->FindString("op");
      if (!comparison && condition->contains("op")) return Error("Specify a comparison name.");
      auto index = column_index(*name);
      if (!index) return base::DictValue().Set("error", error);
      conditions.Append(base::DictValue().Set("column", *index).Set("op", comparison ? *comparison : "eq")
          .Set("value", raw->Clone()));
    }
  }
  auto request = base::DictValue().Set("sheet", static_cast<int>(sheet)).Set("conditions", std::move(conditions))
      .Set("empty", !data.IsValid()).Set("address", Address(data.IsValid() ? data : range));
  base::ListValue column_names;
  if (cross) {
    const auto* rows = options.FindString("rows");
    const auto* columns = options.FindString("columns");
    const auto* measure = options.FindString("value");
    const auto* metric = options.FindString("metric");
    const bool sum = metric && *metric == "sum";
    if (!rows || !columns || (!sum && metric && *metric != "rowCount") || sum != !!measure)
      return Error("Specify row and column headers, and use rowCount or sum with a value header.");
    auto r = column_index(*rows);
    if (!r) return base::DictValue().Set("error", error);
    auto c = column_index(*columns);
    if (!c) return base::DictValue().Set("error", error);
    request.Set("op", "excelCrossTab");
    request.Set("rowColumn", *r);
    request.Set("groupColumn", *c);
    request.Set("rowName", (*headers)[*r - range.first.column]);
    request.Set("metric", sum ? "sum" : "rowCount");
    if (measure) {
      auto value = column_index(*measure);
      if (!value) return base::DictValue().Set("error", error);
      request.Set("valueColumn", *value);
    }
  } else if (group) {
    const auto* by = options.FindString("by");
    const auto* measure = options.FindString("column");
    if (!by || !measure) return Error("Specify both group and value column names.");
    auto key = column_index(*by);
    if (!key) return base::DictValue().Set("error", error);
    auto column = column_index(*measure);
    if (!column) return base::DictValue().Set("error", error);
    request.Set("groupColumn", *key);
    request.Set("valueColumn", *column);
    const auto* metrics = options.FindList("metrics");
    request.Set("metrics", metrics ? metrics->Clone() : base::ListValue().Append("sum").Append("rowCount"));
    request.Set("op", "excelQuery");
  } else {
    base::ListValue indices;
    const auto* names = options.FindList("columns");
    if (names) {
      if (names->size() > 1024) return Error("Select at most 1024 columns.");
      for (const auto& n : *names) {
        auto i = column_index(n.GetString());
        if (!i) return base::DictValue().Set("error", error);
        indices.Append(*i);
        column_names.Append((*headers)[*i - range.first.column]);
      }
    } else {
      for (size_t i = 0; i < headers->size(); ++i) {
        indices.Append(range.first.column + static_cast<int>(i));
        column_names.Append((*headers)[i]);
      }
    }
    if (indices.empty() || indices.size() > 1024) return Error("Select between 1 and 1024 columns.");
    const int limit = options.FindInt("limit").value_or(std::min(64, 1024 / static_cast<int>(indices.size())));
    if (limit < 1 || static_cast<size_t>(limit) > 1024 / indices.size()) return Error("Select up to 1024 values per page.");
    request.Set("op", "excelReadPage");
    request.Set("columns", std::move(indices));
    request.Set("limit", limit);
    if (auto* token = options.FindString("cursor")) {
      int row;
      if (!base::StringToInt(*token, &row) || !data.IsValid() || row < data.first.row || row > data.last.row)
        return Error("Invalid table cursor.");
      request.Set("cursor", row);
    }
  }
  std::set<std::pair<size_t, CellAddress>> writes;
  std::u16string summary;
  auto result = RunExcelRangeOperation(*sheet_, request, writes, summary, error);
  if (!result) return base::DictValue().Set("error", error);
  if (cross) return base::DictValue().Set("matrix", std::move(*result));
  if (group) return base::DictValue().Set("groups", std::move(*result));
  auto out = std::move(*result).TakeDict();
  if (auto next = out.FindInt("nextCursor")) out.Set("nextCursor", base::NumberToString(*next));
  out.Set("columns", std::move(column_names));
  return out;
}
}  // namespace croffice
