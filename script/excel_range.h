#ifndef CROFFICE_SCRIPT_EXCEL_RANGE_H_
#define CROFFICE_SCRIPT_EXCEL_RANGE_H_

#include "base/values.h"
#include "crOffice/office_document.h"

namespace croffice {

base::ListValue ExcelSelectionTables(const OfficeDocument& model, size_t sheet, base::span<const CellRange> areas);

std::optional<base::Value> ReadTableRules(const OfficeDocument& model, const SheetTable& table,
                                          bool sort, std::string& error);
std::optional<SheetOperand> ExcelKeyValue(const OfficeDocument& model, const Block& cell);
bool HasExcelRowData(const Block& cell);
std::optional<std::vector<std::u16string>> ReadExcelHeaders(const OfficeDocument& model, size_t sheet, CellRange header);

std::optional<std::vector<int>> MatchingExcelRows(const OfficeDocument& model, const base::DictValue& request,
    size_t sheet, CellRange range, size_t limit, std::string& error);

std::optional<base::Value> RunExcelRangeOperation(OfficeDocument& model, const base::DictValue& request,
    std::set<std::pair<size_t, CellAddress>>& writes, std::u16string& summary, std::string& error);

}  // namespace croffice
#endif  // CROFFICE_SCRIPT_EXCEL_RANGE_H_
