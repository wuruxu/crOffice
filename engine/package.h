#ifndef CROFFICE_ENGINE_PACKAGE_H_
#define CROFFICE_ENGINE_PACKAGE_H_

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "base/memory/raw_ref.h"
#include "crOffice/engine/xml.h"
#include "crOffice/office_document.h"

class SkCodec;

namespace croffice {
class PresentationArchive;
struct PackageData {
  PackageData();
  ~PackageData();
  size_t PartSize(const std::string& path) const;
  const std::string* ReadPart(const std::string& path, std::string& storage) const;
  std::string original;
  std::map<std::string, std::string> parts;
  std::unique_ptr<PresentationArchive> archive;
  // Edited presentations share the original archive and store only changed parts.
  std::shared_ptr<const PackageData> archive_source;
  std::set<std::string> replaced_parts;
};

// Used on a worker sequence. The codec's stream borrows the retained bytes.
class GifPlayback {
 public:
  struct Frame { SkBitmap bitmap; int duration_ms = 0; };
  GifPlayback(std::shared_ptr<const PackageData> data, const std::string& path);
  ~GifPlayback();
  Frame Next();

 private:
  std::shared_ptr<const PackageData> data_;
  std::string storage_;
  std::unique_ptr<SkCodec> codec_;
  SkBitmap prior_;
  int frame_ = 0, count_ = 0, repetitions_ = 0;
};

std::string ReadChartIconFile(const base::FilePath& path);
gfx::Size EncodedPictureSize(const std::string& bytes);

struct DecodedPicture {
  SkBitmap bitmap;
  sk_sp<SkPicture> vector;
  int64_t cost = 0;  // Bitmap pixels or SVG source bytes.
};
DecodedPicture DecodePackagePicture(std::shared_ptr<const PackageData> data, const std::string& path,
                                    gfx::Size size, bool svg, int64_t budget);

namespace ooxml {
struct Relationship {
  std::string type;
  std::string target;
  bool external;
  bool Is(std::string_view role) const;
};
using Relationships = std::map<std::string, Relationship>;

class Package {
 public:
  explicit Package(const PackageData& data);
  ~Package();
  bool Load();
  static std::unique_ptr<PackageData> OpenEmbedded(const std::string& bytes);
  Node* Part(const std::string& path, bool opening_sheet = false);
  bool ReadWorksheetRows(const std::string& path, Node& sheet_data, bool retain, WorksheetRowVisitor visit,
                         std::optional<base::span<const size_t>> selected = std::nullopt);
  std::set<std::string> removed_parts;
  std::string RelationshipPart(const std::string& source) const;
  bool ReadLinks(const std::string& source, Relationships& links);
  std::string FindPart(const std::string& path) const;
  bool AddPart(const std::string& path, std::string bytes, const std::string& type);
  bool RegisterBinaryPart(const std::string& path, const std::string& type);
  std::string Type(const std::string& path) const;
  const raw_ref<const PackageData> data;
  std::string main;
  bool signed_package = false;
  bool main_depth_exceeded = false;
  std::string unsupported_part;
  std::map<std::string, std::unique_ptr<XmlPart>> xml;
 private:
  std::map<std::string, std::string> defaults_;
  std::map<std::string, std::string> overrides_;
  std::map<std::string, std::string> names_;
  size_t xml_bytes_ = 0;
  size_t xml_nodes_ = 0;
};

std::string ChartWorkbookPart(Package& package, const std::string& chart, Node* root);
bool MakeChartDataWorkbook(const WordChartData& chart, const std::string* previous, const std::string& category_formula,
                           std::string& sheet_name, std::string& bytes);
bool WriteChartWorkbook(Package& package, const DocumentEdits::ChartWorkbook& edit,
                        std::map<std::string, std::string>& replacements, const std::string& only_chart = {});
bool ReadModel(Package& package, OfficeDocument& document, DocumentEdits edits,
               std::map<std::string, std::string>& replacements, const WordFieldValues& fields = {});
}  // namespace ooxml
}  // namespace croffice
#endif
