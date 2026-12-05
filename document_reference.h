#ifndef CROFFICE_DOCUMENT_REFERENCE_H_
#define CROFFICE_DOCUMENT_REFERENCE_H_

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/values.h"

namespace croffice {
class OfficeDocument;
struct OfficeChart;
struct PackageData;

// Owned by one command. Reads on the Codex transport and script workers are sequential.
class DocumentReference {
 public:
  DocumentReference(const OfficeDocument& document, std::u16string name);
  ~DocumentReference();
  base::DictValue Describe() const;
  struct PreviewCursor {
    int slide = 1, paragraph = 0, character = 0;
    int chart = 1, series = 1, point = 0;
  };
  base::DictValue NextPreview(PreviewCursor& cursor) const;
  base::DictValue Read(const base::DictValue& options) const;

 private:
  struct Paragraph {
    std::u16string text;
    int table, row, column, heading;
    bool title;
    size_t section_end = 0;
  };
  struct Chart {
    std::shared_ptr<const OfficeChart> data;
    size_t location;  // Paragraph index, worksheet index or slide index.
    std::string anchor;
    int shape = -1;
  };
  struct TableCell {
    int column_span = 1, row_span = 1;
    std::vector<size_t> paragraphs;
  };
  struct Table {
    int first_paragraph, heading, rows = 0, columns = 0;
    std::map<std::pair<int, int>, TableCell> cells;
  };
  base::DictValue ListTables(const base::DictValue& options) const;
  base::DictValue ReadTableMatrix(const base::DictValue& options) const;
  const OfficeChart& ResolvedChart(size_t index) const;
  base::DictValue ListCharts(const base::DictValue& options) const;
  base::DictValue ReadSection(const base::DictValue& options) const;
  base::DictValue ReadChart(const base::DictValue& options) const;
  base::DictValue ReadParagraphs(const base::DictValue& options, size_t budget, size_t end = SIZE_MAX) const;
  base::DictValue Outline(const base::DictValue& options) const;
  base::DictValue FindText(const base::DictValue& options) const;
  base::DictValue TableQuery(const base::DictValue& options, std::string_view action) const;
  base::DictValue SheetRange(const base::DictValue& options, bool typed) const;
  std::u16string name_;
  std::string format_;
  std::vector<std::vector<Paragraph>> pages_;
  std::vector<Chart> charts_;
  std::vector<Table> tables_;
  mutable std::unique_ptr<OfficeChart> resolved_chart_;
  mutable size_t resolved_index_ = SIZE_MAX;
  std::shared_ptr<const PackageData> slide_package_;
  mutable std::string book_part_;
  mutable std::unique_ptr<OfficeDocument> chart_book_;
  std::unique_ptr<OfficeDocument> sheet_;
};
}  // namespace croffice
#endif
