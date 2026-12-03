#ifndef CROFFICE_SCRIPT_EXCEL_RANGE_H_
#define CROFFICE_SCRIPT_EXCEL_RANGE_H_

#include "base/values.h"
#include "crOffice/office_document.h"

namespace croffice {

bool HasExcelRowData(const Block& cell);

std::optional<base::Value> RunExcelRangeOperation(OfficeDocument& model, const base::DictValue& request,
    std::set<std::pair<size_t, CellAddress>>& writes, std::u16string& summary, std::string& error);

}  // namespace croffice
#endif  // CROFFICE_SCRIPT_EXCEL_RANGE_H_
