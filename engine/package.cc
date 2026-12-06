#include "crOffice/engine/package.h"

#include "crOffice/engine/chart_xml.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <set>

#include "base/files/file.h"
#include "base/files/file_util.h"
#include "base/files/scoped_file.h"
#include "base/files/scoped_temp_dir.h"
#include "crOffice/engine/model.h"
#include "base/functional/callback_helpers.h"
#include "base/functional/bind.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/synchronization/lock.h"
#include "crOffice/engine/metafile.h"
#include "crypto/hash.h"
#include "libcr/svg/svg_decoder.h"
#include "third_party/skia/experimental/rust_jpeg/decoder/SkJpegRustDecoder.h"
#include "third_party/skia/include/codec/SkCodecAnimation.h"
#include "third_party/skia/include/codec/SkBmpRustDecoder.h"
#include "third_party/skia/include/codec/SkGifDecoder.h"
#include "third_party/skia/include/codec/SkPngRustDecoder.h"
#include "third_party/skia/include/core/SkStream.h"
#include "third_party/zlib/contrib/minizip/unzip.h"
#include "third_party/zlib/contrib/minizip/zip.h"
#include "third_party/zlib/google/zip_reader.h"

namespace croffice {
// The immutable compressed snapshot backs both the model and media workers.
// ZipReader validates paths; minizip's directory positions allow direct seeks.
class PresentationArchive {
 public:
  explicit PresentationArchive(const std::string& bytes) : bytes_(bytes) {
    zlib_filefunc64_def io = {};
    io.opaque = this;
    io.zopen64_file = [](void* self, const void*, int) { return self; };
    io.zread_file = [](void* self, void*, void* out, uLong length) -> uLong {
      auto& archive = *static_cast<PresentationArchive*>(self);
      auto read = archive.bytes_.get().copy(static_cast<char*>(out), length, archive.offset_);
      archive.offset_ += read;
      return read;
    };
    io.ztell64_file = [](void* self, void*) -> ZPOS64_T {
      return static_cast<PresentationArchive*>(self)->offset_;
    };
    io.zseek64_file = [](void* self, void*, ZPOS64_T offset, int origin) -> long {
      auto& archive = *static_cast<PresentationArchive*>(self);
      const size_t size = archive.bytes_->size();
      if (offset > size) return -1;
      if (origin == ZLIB_FILEFUNC_SEEK_SET) archive.offset_ = offset;
      else if (origin == ZLIB_FILEFUNC_SEEK_END) archive.offset_ = size - offset;
      else if (origin == ZLIB_FILEFUNC_SEEK_CUR && offset <= size - archive.offset_) archive.offset_ += offset;
      else return -1;
      return 0;
    };
    io.zclose_file = [](void*, void*) { return 0; };
    io.zerror_file = [](void*, void*) { return 0; };
    file_ = unzOpen2_64(nullptr, &io);
  }
  ~PresentationArchive() { if (file_) unzClose(file_); }

  bool Index(const zip::ZipReader::Entry& entry, size_t ordinal) {
    if (!file_ || (ordinal > 1 && unzGoToNextFile(file_) != UNZ_OK)) return false;
    if (entry.is_directory) return true;
    unz64_file_pos pos;
    if (unzGetFilePos64(file_, &pos) != UNZ_OK || pos.num_of_file != ordinal - 1) return false;
    return entries_.emplace(entry.path_in_original_encoding,
                            Entry{pos, static_cast<size_t>(entry.original_size)}).second;
  }

  bool Read(const std::string& name, std::string& out) {
    const auto it = entries_.find(name);
    if (it == entries_.end()) return false;
    base::AutoLock guard(lock_);
    const auto& entry = it->second;
    if (unzGoToFilePos64(file_, &entry.position) != UNZ_OK || unzOpenCurrentFile(file_) != UNZ_OK) return false;
    out.resize(entry.size);
    size_t written = 0;
    while (written < out.size()) {
      auto remaining = base::span(out).subspan(written);
      int n = unzReadCurrentFile(file_, remaining.data(), std::min<size_t>(remaining.size(), 65536));
      if (n <= 0) break;
      written += n;
    }
    char extra;
    const bool complete = written == entry.size && unzReadCurrentFile(file_, &extra, 1) == 0;
    return unzCloseCurrentFile(file_) == UNZ_OK && complete;
  }
  size_t Size(const std::string& name) const { return entries_.at(name).size; }

 private:
  struct Entry { unz64_file_pos position; size_t size; };
  const raw_ref<const std::string> bytes_;
  size_t offset_ = 0;
  unzFile file_ = nullptr;
  std::map<std::string, Entry> entries_;
  base::Lock lock_;
};

PackageData::PackageData() = default;
PackageData::~PackageData() = default;
size_t PackageData::PartSize(const std::string& path) const {
  if (archive_source && !replaced_parts.contains(path)) return archive_source->PartSize(path);
  return archive ? archive->Size(path) : parts.at(path).size();
}
const std::string* PackageData::ReadPart(const std::string& path, std::string& storage) const {
  auto part = parts.find(path);
  if (part == parts.end()) return nullptr;
  if (archive_source && !replaced_parts.contains(path)) return archive_source->ReadPart(path, storage);
  if (archive) return archive->Read(path, storage) ? &storage : nullptr;
  return &part->second;
}
namespace {
constexpr size_t kArchiveLimit = 256u << 20;
constexpr size_t kExpandedLimit = 384u << 20;

bool UnpackBytes(PackageData& data, bool lazy) {
  zip::ZipReader zip;
  if (data.original.size() > kArchiveLimit || !zip.OpenFromString(data.original)) return false;
  if (lazy) data.archive = std::make_unique<PresentationArchive>(data.original);
  size_t expanded = 0;
  size_t entries = 0;
  while (const auto* entry = zip.Next()) {
    if (++entries > 65535 || entry->is_unsafe || entry->is_symbolic_link || entry->is_encrypted)
      return false;
    if (entry->is_directory) {
      if (data.archive && !data.archive->Index(*entry, entries)) return false;
      continue;
    }
    const auto& name = entry->path_in_original_encoding;
    if (name.empty() || name.front() == '/' || name.find_first_of("\\?#") != name.npos ||
        name.find('\0') != name.npos || name != entry->path.value() ||
        entry->original_size < 0 || static_cast<uint64_t>(entry->original_size) > kExpandedLimit - expanded)
      return false;
    auto [it, inserted] = data.parts.try_emplace(name);
    if (!inserted) return false;
    if (data.archive) {
      if (!data.archive->Index(*entry, entries)) return false;
    } else if (!zip.ExtractCurrentEntryToString(entry->original_size + 1, &it->second) ||
               it->second.size() != static_cast<size_t>(entry->original_size)) return false;
    expanded += entry->original_size;
  }
  return zip.ok();
}

bool Unpack(const base::FilePath& source, PackageData& data) {
  if (source.empty()) {
    data.parts = {
      {"[Content_Types].xml", R"(<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/></Types>)"},
      {"_rels/.rels", R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="word/document.xml"/></Relationships>)"},
      {"word/document.xml", R"(<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"><w:body><w:p/><w:sectPr><w:pgSz w:w="11906" w:h="16838"/><w:pgMar w:top="1440" w:bottom="1440" w:left="1440" w:right="1440" w:header="720" w:footer="720" w:gutter="0"/></w:sectPr></w:body></w:document>)"}
    };
    return true;
  }
  return base::ReadFileToStringWithMaxSize(source, &data.original, kArchiveLimit) &&
         UnpackBytes(data, base::EqualsCaseInsensitiveASCII(source.Extension(), ".pptx"));
}

std::optional<std::string> Digest(const base::FilePath& file) {
  base::File input(file, base::File::FLAG_OPEN | base::File::FLAG_READ);
  if (!input.IsValid()) {
    if (input.error_details() == base::File::FILE_ERROR_NOT_FOUND) return std::string();
    return std::nullopt;
  }
  std::array<uint8_t, crypto::hash::kSha256Size> hash;
  if (!crypto::hash::HashFile(crypto::hash::kSha256, &input, hash)) return std::nullopt;
  return base::HexEncode(hash);
}

bool Pack(const base::FilePath& file, const PackageData& data,
          const std::map<std::string, std::string>& replacements, const std::set<std::string>& removed) {
  if (removed.empty() && replacements.empty() && !data.original.empty())
    return base::WriteFile(file, data.original);
  zipFile archive = zipOpen64(file.value().c_str(), APPEND_STATUS_CREATE);
  if (!archive) return false;
  auto write = [&](const std::string& name, const std::string& value) {
    if (zipOpenNewFileInZip(archive, name.c_str(), nullptr, nullptr, 0, nullptr, 0,
                            nullptr, Z_DEFLATED, Z_DEFAULT_COMPRESSION) != ZIP_OK) return false;
    bool ok = zipWriteInFileInZip(archive, value.data(), value.size()) == ZIP_OK;
    return zipCloseFileInZip(archive) == ZIP_OK && ok;
  };
  bool ok = true;
  for (const auto& [name, value] : data.parts) {
    if (removed.contains(name)) continue;
    auto it = replacements.find(name);
    std::string storage;
    const auto* bytes = it == replacements.end() ? data.ReadPart(name, storage) : &it->second;
    if (!bytes || !write(name, *bytes)) { ok = false; break; }
  }
  for (const auto& [name, value] : replacements) {
    if (!ok) break;
    if (!data.parts.contains(name)) ok = write(name, value);
  }
  return zipClose(archive, nullptr) == ZIP_OK && ok;
}
std::unique_ptr<SkCodec> PictureCodec(const std::string& bytes) {
  const SkCodecs::Decoder decoders[] = {SkPngRustDecoder::Decoder(), SkGifDecoder::Decoder(),
                                        SkJpegRustDecoder::Decoder(), SkBmpRustDecoder::Decoder()};
  for (const auto& decoder : decoders) {
    if (!decoder.isFormat(bytes.data(), bytes.size())) continue;
    SkCodec::Result status;
    auto codec = decoder.makeFromStream(std::make_unique<SkMemoryStream>(bytes.data(), bytes.size(), false), &status, nullptr);
    return status == SkCodec::kSuccess ? std::move(codec) : nullptr;
  }
  return nullptr;
}

SkBitmap DecodePicture(const std::string& bytes, gfx::Size size, int64_t budget) {
  if (budget <= 0 || size.IsEmpty()) return {};
  auto codec = PictureCodec(bytes);
  if (!codec) {
    const double scale = std::min(2.0, std::sqrt(
        double(std::min<int64_t>(budget, 4 * 1024 * 1024)) / size.width() / size.height()));
    gfx::Size raster(std::max(1, static_cast<int>(size.width() * scale)),
                     std::max(1, static_cast<int>(size.height() * scale)));
    if (int64_t{raster.width()} * raster.height() > budget) return {};
    return DecodeMetafile(base::as_byte_span(bytes), raster);
  }
  auto info = codec->getInfo().makeColorType(kN32_SkColorType);
  if (!info.isOpaque()) info = info.makeAlphaType(kPremul_SkAlphaType);
  int64_t pixels = int64_t{info.width()} * info.height();
  SkBitmap bitmap;
  if (pixels <= 0 || pixels > std::min<int64_t>(budget, 16 * 1024 * 1024) ||
      !bitmap.tryAllocPixels(info) || codec->getPixels(bitmap.pixmap()) != SkCodec::kSuccess)
    return {};
  bitmap.setImmutable();
  return bitmap;
}

// Picture bullets use their intrinsic aspect ratio when measuring slide text.
void ReadBulletSizes(const PackageData& data, OfficeDocument& doc) {
  std::map<std::string, gfx::Size> sizes;
  for (auto& block : doc.blocks) {
    if (!block.slide_bullet_image) continue;
    auto& bullet = *block.slide_bullet_image;
    auto [it, inserted] = sizes.try_emplace(bullet.part);
    if (inserted) {
      std::string storage;
      if (const auto* bytes = data.ReadPart(bullet.part, storage)) {
        if (auto codec = PictureCodec(*bytes)) {
          const auto info = codec->getInfo();
          it->second = gfx::Size(info.width(), info.height());
        }
      }
    }
    if (!it->second.IsEmpty()) bullet.size = it->second;
  }
}
}  // namespace

GifPlayback::GifPlayback(std::shared_ptr<const PackageData> data, const std::string& path)
    : data_(std::move(data)) {
  auto* bytes = data_->ReadPart(path, storage_);
  if (!bytes || !SkGifDecoder::IsGif(bytes->data(), bytes->size())) return;
  codec_ = PictureCodec(*bytes);
  if (!codec_ || codec_->dimensions().area() > 16 * 1024 * 1024) return;
  count_ = codec_->getFrameCount();
  repetitions_ = codec_->getRepetitionCount();
}

std::string ReadChartIconFile(const base::FilePath& path) {
  std::string bytes;
  if (!base::ReadFileToStringWithMaxSize(path, &bytes, 4u << 20) ||
      (!SkPngRustDecoder::IsPng(bytes.data(), bytes.size()) && !SkJpegRustDecoder::IsJpeg(bytes.data(), bytes.size())) ||
      DecodePicture(bytes, gfx::Size(96, 96), 16 * 1024 * 1024).drawsNothing()) return {};
  return bytes;
}

gfx::Size EncodedPictureSize(const std::string& bytes) {
  auto codec = PictureCodec(bytes);
  return codec ? gfx::Size(codec->dimensions().width(), codec->dimensions().height()) : gfx::Size();
}

GifPlayback::~GifPlayback() = default;

GifPlayback::Frame GifPlayback::Next() {
  Frame result;
  if (count_ <= 1 || frame_ == count_) return result;
  SkCodec::FrameInfo info;
  if (!codec_->getFrameInfo(frame_, &info)) return result;
  const auto pixels = codec_->getInfo().makeColorType(kN32_SkColorType).makeAlphaType(kPremul_SkAlphaType);
  if (!result.bitmap.tryAllocPixels(pixels)) return {};
  SkCodec::Options options;
  options.fFrameIndex = frame_;
  if (info.fRequiredFrame != SkCodec::kNoFrame && !prior_.drawsNothing() &&
      prior_.readPixels(result.bitmap.pixmap())) options.fPriorFrame = frame_ - 1;
  if (codec_->getPixels(result.bitmap.pixmap(), &options) != SkCodec::kSuccess) return {};
  result.bitmap.setImmutable();
  if (info.fDisposalMethod == SkCodecAnimation::DisposalMethod::kRestorePrevious) prior_.reset();
  else prior_ = result.bitmap;
  result.duration_ms = std::max(10, info.fDuration);
  if (++frame_ == count_) {
    prior_.reset();
    if (repetitions_ != 0) {
      if (repetitions_ > 0) --repetitions_;
      frame_ = 0;
    }
  }
  return result;
}

DecodedPicture DecodePackagePicture(std::shared_ptr<const PackageData> data, const std::string& path,
                                    gfx::Size size, bool svg, int64_t budget) {
  DecodedPicture picture;
  if (!data->parts.contains(path) || budget <= 0) return picture;
  if (svg && (data->PartSize(path) > libcr::kSvgByteLimit || data->PartSize(path) > static_cast<uint64_t>(budget)))
    return picture;
  std::string storage;
  const auto* bytes = data->ReadPart(path, storage);
  if (!bytes) return picture;
  if (svg) {
    if (auto decoder = libcr::SvgDecoder::LoadBytes(base::as_byte_span(*bytes), nullptr))
      picture.vector = decoder->Record(base::TimeDelta());
    if (picture.vector) picture.cost = bytes->size();
  } else {
    picture.bitmap = DecodePicture(*bytes, size, budget);
    picture.cost = int64_t{picture.bitmap.width()} * picture.bitmap.height();
  }
  return picture;
}

namespace {
std::unique_ptr<OfficeDocument> ReadViewport(std::shared_ptr<const PackageData> data,
                                             ooxml::Package& package, OpeningViewport viewport) {
  auto doc = std::make_unique<OfficeDocument>();
  doc->opening_viewport = viewport;
  std::map<std::string, std::string> unused;
  if (!ooxml::ReadModel(package, *doc, {}, unused) || !doc->opening_viewport->section) return nullptr;
  if (doc->format == "pptx") ReadBulletSizes(*data, *doc);
  doc->snapshot = std::move(data);
  return doc;
}

bool HasDeferredContent(ooxml::Package& package) {
  const auto type = package.Type(package.main);
  if (type.ends_with("presentationml.presentation.main+xml")) {
    auto* root = package.Part(package.main);
    auto* slides = root ? root->First(ooxml::Ns::kPresentation, "sldIdLst") : nullptr;
    return slides && slides->All(ooxml::Ns::kPresentation, "sldId").size() > 1;
  }
  if (!type.ends_with("spreadsheetml.sheet.main+xml")) return false;
  size_t sheets = 0;
  for (const auto& [path, bytes] : package.data->parts) {
    if (package.Type(path).ends_with("spreadsheetml.worksheet+xml") &&
        (++sheets > 1 || package.data->PartSize(path) >= (1u << 20))) return true;
  }
  return false;
}
}  // namespace

std::unique_ptr<OfficeDocument> OfficeDocument::Preview(std::shared_ptr<const PackageData> data,
                                                       OpeningViewport viewport) {
  ooxml::Package package(*data);
  if (!package.Load()) return nullptr;
  return ReadViewport(data, package, viewport);
}

std::unique_ptr<OfficeDocument> OfficeDocument::Open(const base::FilePath& source, int viewport_height,
                                                     PreviewCallback preview, bool* depth_exceeded, std::string* unsupported_part) {
  if (depth_exceeded) *depth_exceeded = false;
  if (unsupported_part) unsupported_part->clear();
  auto data = std::make_shared<PackageData>();
  if (!Unpack(source, *data)) return nullptr;
  auto document = std::make_unique<OfficeDocument>();
  ooxml::Package package(*data);
  base::ScopedClosureRunner report(base::BindOnce([](const ooxml::Package* input, std::string* output) {
    if (output) *output = input->unsupported_part;
  }, base::Unretained(&package), base::Unretained(unsupported_part)));
  std::map<std::string, std::string> unused;
  if (!package.Load()) return nullptr;
  if (preview && HasDeferredContent(package)) {
    OpeningViewport viewport;
    viewport.height = viewport_height;
    if (auto first = ReadViewport(data, package, viewport)) {
      first->path = source;
      std::move(preview).Run(std::move(first));
    }
  }
  if (!ooxml::ReadModel(package, *document, {}, unused)) {
    if (depth_exceeded) *depth_exceeded = package.main_depth_exceeded;
    return nullptr;
  }
  document->snapshot = data;
  if (!document->refresh_caches_on_open.empty() && !package.signed_package) {
    DocumentEdits refresh;
    refresh.refresh_pivots = true;
    refresh.opening_pivot_caches = document->refresh_caches_on_open;
    // Apply against a private snapshot. A report that cannot be rebuilt must
    // still open with its saved results and without partially rewritten caches.
    auto refreshed = ApplyPackageAction(data, {}, std::move(refresh));
    if (refreshed && refreshed->snapshot) document = std::move(refreshed);
    else if (!refreshed && document->refresh_caches_on_open.size() > 1) {
      const auto caches = document->refresh_caches_on_open;
      for (const auto& cache : caches) {
        DocumentEdits single;
        single.refresh_pivots = true;
        single.opening_pivot_caches.insert(cache);
        auto next = ApplyPackageAction(document->snapshot, {}, std::move(single));
        if (next && next->snapshot) document = std::move(next);
      }
    }
  }
  document->path = source.empty() ? source : base::MakeAbsoluteFilePathNoResolveSymbolicLinks(source).value_or(source);
  if (document->update_fields_on_open || document->has_property_fields)
    document->UpdateWordFields(false, !document->update_fields_on_open);
  if (document->format == "xlsx") document->RecalculateOnOpen();
  if (document->format == "pptx") ReadBulletSizes(*data, *document);
  document->digest = base::HexEncode(crypto::hash::Sha256(data->original));
  return document;
}

std::unique_ptr<OfficeDocument> OfficeDocument::OpenChartWorkbook(std::shared_ptr<const PackageData> source, std::string part) {
  return source ? ReadChartWorkbook(*source, part) : nullptr;
}

std::unique_ptr<OfficeDocument> OfficeDocument::ReadChartWorkbook(const PackageData& source, const std::string& part) {
  auto data = std::make_shared<PackageData>();
  if (!source.parts.contains(part) || source.PartSize(part) > kArchiveLimit) return nullptr;
  std::string storage;
  const auto* bytes = source.ReadPart(part, storage);
  if (!bytes) return nullptr;
  if (bytes == &storage) data->original = std::move(storage);
  else data->original = *bytes;
  if (!UnpackBytes(*data, false)) return nullptr;
  ooxml::Package package(*data);
  auto workbook = std::make_unique<OfficeDocument>();
  std::map<std::string, std::string> unused;
  if (!package.Load() || package.signed_package ||
      package.Type(package.main) != "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml" ||
      !ooxml::ReadModel(package, *workbook, {}, unused) ||
      workbook->format != "xlsx") return nullptr;
  workbook->snapshot = std::move(data);
  workbook->RecalculateOnOpen();
  return workbook;
}

namespace {
bool UpdateCategoryLevels(ooxml::Node* ref, const SheetCommand::RangeArgument& source,
                          const OfficeDocument& original, const OfficeDocument& workbook, bool& changed) {
  if (source.sheet >= workbook.sections.size()) return false;
  const auto& range = source.cells;
  auto collect = [&](const OfficeDocument& doc, size_t sheet, auto& result) {
    return doc.VisitSheetCells(sheet, range, [&](const Block& cell) {
      auto text = cell.CellValueText();
      if (!text.empty()) result.emplace(CellAddress{cell.row, cell.column}, std::move(text));
      return true;
    });
  };
  std::map<CellAddress, std::u16string> old, current;
  auto prior = std::ranges::find(original.sections, workbook.sections[source.sheet]);
  if (prior == original.sections.end() || !collect(original, prior - original.sections.begin(), old) ||
      !collect(workbook, source.sheet, current)) return false;
  if (old == current && ooxml::First(ref, ooxml::Ns::kChart, "multiLvlStrCache")) return true;
  return ooxml::WriteCategoryLevels(ref, source, workbook, current, changed, &old);
}
}  // namespace

// Preserve imported worksheets and reuse a chart-owned sheet on subsequent edits.
bool ooxml::MakeChartDataWorkbook(const WordChartData& chart, const std::string* previous, const std::string& category_formula,
                                  std::string& sheet_name, std::string& bytes) {
  PackageData data;
  if (previous) {
    data.original = *previous;
    if (!UnpackBytes(data, false)) return false;
  } else {
    data.parts["[Content_Types].xml"] = R"(<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Override PartName="/xl/workbook.xml" ContentType="application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml"/></Types>)";
    data.parts["_rels/.rels"] = R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="xl/workbook.xml"/></Relationships>)";
    data.parts["xl/workbook.xml"] = R"(<workbook xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main"><sheets/></workbook>)";
  }
  Package pkg(data);
  if (!pkg.Load() || pkg.signed_package) return false;
  auto* book = pkg.Part(pkg.main);
  auto* sheets = First(book, S, "sheets");
  if (!sheets || First(book, S, "workbookProtection")) return false;
  OfficeDocument document;
  Model writer(pkg, document);
  const std::string rel_ns = book->uri.starts_with("http://purl.oclc.org/") ?
      "http://purl.oclc.org/ooxml/officeDocument/relationships" : "http://schemas.openxmlformats.org/officeDocument/2006/relationships";
  std::set<std::string> names;
  unsigned max_id = 0;
  std::string path;
  for (auto* sheet : sheets->All(S, "sheet")) {
    names.insert(base::ToLowerASCII(sheet->Attr("name")));
    unsigned id;
    if (!base::StringToUint(sheet->Attr("sheetId"), &id) || id >= INT_MAX) return false;
    max_id = std::max(max_id, id);
    const auto name = sheet->Attr("name");
    if (name.starts_with("ChartData") && name.find_first_not_of("0123456789", 9) == name.npos &&
        category_formula.starts_with("'" + name + "'!$A$2")) {
      auto linked = chart_xml::LinkedPart(pkg, pkg.main, sheet, "worksheet");
      if (linked.starts_with(pkg.main.substr(0, pkg.main.rfind('/') + 1) + "worksheets/crOfficeChartData")) {
        path = std::move(linked);
        sheet_name = name;
      }
    }
  }
  Node* rows = nullptr;
  if (path.empty()) {
    sheet_name = "ChartData";
    for (unsigned i = 2; names.contains(base::ToLowerASCII(sheet_name)); ++i)
      sheet_name = "ChartData" + base::NumberToString(i);
    path = chart_xml::NewPart(pkg, pkg.main, "worksheets/crOfficeChartData");
    if (!pkg.AddPart(path, "<worksheet xmlns=\"" + book->uri + "\"/>",
                     "application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml")) return false;
    auto* sheet = sheets->Add("sheet");
    sheet->SetAttr("name", sheet_name);
    sheet->SetAttr("sheetId", base::NumberToString(max_id + 1));
    if (!chart_xml::LinkPart(writer, pkg.main, sheet, rel_ns, "worksheet", path)) return false;
    rows = pkg.Part(path)->Add("sheetData");
  } else {
    auto* worksheet = pkg.Part(path);
    rows = First(worksheet, S, "sheetData");
    if (!rows || First(worksheet, S, "sheetProtection")) return false;
    rows->children.clear();
    if (auto* dimension = First(worksheet, S, "dimension"))
      dimension->SetAttr("ref", "A1:" + CellAddress{static_cast<int>(chart.categories.size() + 1),
                                                     static_cast<int>(chart.series.size())}.Name());
  }
  for (size_t row = 0; row <= chart.categories.size(); ++row) {
    auto* line = rows->Add("row");
    line->SetAttr("r", base::NumberToString(row + 1));
    for (size_t col = 0; col <= chart.series.size(); ++col) {
      if (!row && !col) continue;
      auto* cell = line->Add("c");
      cell->SetAttr("r", CellAddress{static_cast<int>(row + 1), static_cast<int>(col)}.Name());
      if (row && col) {
        cell->Add("v")->SetText(base::NumberToString(chart.series[col - 1].values[row - 1]));
      } else {
        cell->SetAttr("t", "inlineStr");
        const auto& text = row ? chart.categories[row - 1] : chart.series[col - 1].name;
        cell->Add("is")->Add("t")->SetText(EncodeSheetString(base::UTF8ToUTF16(text)), true);
      }
    }
  }
  writer.modified.insert({"[Content_Types].xml", pkg.main, path});
  std::map<std::string, std::string> parts;
  for (const auto& name : writer.modified) parts[name] = pkg.xml.at(name)->Serialize();
  base::ScopedTempDir directory;
  if (!directory.CreateUniqueTempDir()) return false;
  auto output = directory.GetPath().AppendASCII("chart.xlsx");
  return Pack(output, data, parts, {}) && base::ReadFileToStringWithMaxSize(output, &bytes, kArchiveLimit);
}

bool ooxml::WriteChartWorkbook(Package& package, const DocumentEdits::ChartWorkbook& edit,
                               std::map<std::string, std::string>& replacements, const std::string& only_chart) {
  if (!edit.snapshot || !edit.changes || (only_chart.empty() && !package.data->parts.contains(edit.part))) return false;
  Package input(*edit.snapshot);
  OfficeDocument book;
  std::map<std::string, std::string> changed;
  if (!input.Load() || input.signed_package || !ReadModel(input, book, *edit.changes, changed) || book.format != "xlsx")
    return false;
  PackageData final_data;
  final_data.parts = edit.snapshot->parts;
  for (auto& [name, value] : changed) final_data.parts[name] = std::move(value);
  for (const auto& name : input.removed_parts) final_data.parts.erase(name);
  Package final_book(final_data);
  OfficeDocument values;
  Model model(final_book, values);
  model.saving = true;
  values.format = "xlsx";
  if (!final_book.Load() || !final_book.ReadLinks(final_book.main, model.links)) return false;
  auto* main = final_book.Part(final_book.main);
  if (!main || !main->Is(S, "workbook") || !model.Workbook(main)) return false;
  model.chart_sources.clear();
  model.modified.clear();
  std::unique_ptr<OfficeDocument> original_book;
  bool linked = false;
  size_t point_count = 0;
  std::vector<std::string> chart_parts;
  if (!only_chart.empty()) chart_parts.push_back(only_chart);
  else {
    for (const auto& [path, part] : package.data->parts)
      if (ContentType(package, path, "drawingml.chart") || package.Type(path) == "application/vnd.ms-office.chartex+xml")
        chart_parts.push_back(path);
  }
  for (const auto& path : chart_parts) {
    auto* root = package.Part(path);
    if (!root || ChartWorkbookPart(package, path, root) != edit.part) continue;
    linked = true;
    std::vector<Node*> pending{root};
    while (!pending.empty()) {
      auto* node = pending.back();
      pending.pop_back();
      if (node->Is(Ns::kChart, "multiLvlStrRef")) {
        auto range = ChartSourceRange(node, values, 0);
        if (!range) return false;
        const auto& cells = range->cells;
        point_count += size_t(cells.last.row - cells.first.row + 1) * (cells.last.column - cells.first.column + 1);
        if (point_count > 4 * kMaxDocumentBlocks) return false;
        if (!original_book) {
          Package original_package(*edit.snapshot);
          original_book = std::make_unique<OfficeDocument>();
          std::map<std::string, std::string> unused;
          if (!original_package.Load() || !ReadModel(original_package, *original_book, {}, unused)) return false;
        }
        bool touched = false;
        if (!UpdateCategoryLevels(node, *range, *original_book, values, touched)) return false;
        if (touched) model.modified.insert(path);
        continue;
      }
      if (node->Is(Ns::kChart, "strRef") || node->Is(Ns::kChart, "numRef") || node->Is(Ns::kChart2012, "datalabelsRange") ||
          ((node->Is(Ns::kChartEx, "numDim") || node->Is(Ns::kChartEx, "strDim")) && node->First(Ns::kChartEx, "f"))) {
        auto range = ChartSourceRange(node, values, 0);
        if (!range && node->Is(Ns::kChart2012, "datalabelsRange")) continue;  // Keep cached external labels.
        if (!range) return false;
        const auto& cells = range->cells;
        point_count += cells.CellCount();
        if (point_count > 4 * kMaxDocumentBlocks) return false;
        model.chart_sources.emplace(node, Model::ChartSource{path, node, *range});
      } else for (const auto& child : node->children) pending.push_back(child.get());
    }
  }
  if (!linked || !model.WriteChartCaches({}, true)) return false;
  // A caller editing one chart serializes its final XML after all ordered edits.
  if (only_chart.empty()) {
    for (const auto& path : model.modified)
      if (package.xml.contains(path)) replacements[path] = package.xml.at(path)->Serialize();
  }
  base::ScopedTempDir directory;
  if (!directory.CreateUniqueTempDir()) return false;
  const auto output = directory.GetPath().AppendASCII("workbook.xlsx");
  return Pack(output, final_data, {}, {}) &&
         base::ReadFileToStringWithMaxSize(output, &replacements[edit.part], kArchiveLimit);
}

std::unique_ptr<OfficeDocument> OfficeDocument::ReviewPreview(std::shared_ptr<const PackageData> source,
    DocumentEdits changes, bool original) {
  if (!source) return nullptr;
  if (!changes.empty()) {
    auto current = ApplyPackageAction(source, {}, std::move(changes));
    if (!current) return nullptr;
    if (current->snapshot) source = current->snapshot;
  }
  ooxml::Package package(*source);
  auto result = std::make_unique<OfficeDocument>();
  std::map<std::string, std::string> unused;
  if (!package.Load()) return nullptr;
  result->original_preview = original;
  package.signed_package = true;  // Read-only bindings for this private projection.
  if (!ooxml::ReadModel(package, *result, {}, unused) || result->format != "docx") return nullptr;
  result->snapshot = std::move(source);
  return result;
}

std::unique_ptr<OfficeDocument> OfficeDocument::ApplyPackageAction(std::shared_ptr<const PackageData> source,
    DocumentEdits changes, DocumentEdits action) {
  auto tab_actions = std::exchange(action.tab_actions, {});
  auto decisions = std::exchange(action.revision_decisions, {});
  const bool slide_batch = !tab_actions.empty() && std::ranges::all_of(tab_actions, [](const auto& item) {
    return std::holds_alternative<DocumentEdits::SlideAction>(item);
  });
  if (!source || ((source->archive || source->archive_source) && !action.word_drawing_move && !action.comment_reply && action.comment_resolutions.empty() && action.comment_authors.empty() && action.comment_edits.empty() && action.sheet_note_texts.empty() && action.added_comments.empty() && action.chart_workbooks.empty() && action.slide_objects.empty() && action.slide_transform_edits.empty() && !action.slide_action && !action.slide_outline_collapse && !(action.sheet_action && action.sheet_action->kind == DocumentEdits::SheetAction::Kind::kCustomView) && !action.note_text && action.word_note_edits.empty() && action.speaker_note_edits.empty() && action.shape_fills.empty() && action.shape_outlines.empty() && action.shape_offsets.empty() && action.picture_sizes.empty() && !slide_batch))
    return nullptr;
  auto data = std::make_shared<PackageData>();
  data->parts = source->parts;
  data->archive_source = source->archive ? source : source->archive_source;
  data->replaced_parts = source->replaced_parts;
  // Read the action against a snapshot containing all pending cell or text edits.
  bool changed = false;
  std::set<std::pair<size_t, int>> inserted_word_rows;
  const auto grants = changes.range_grants;
  auto apply = [&](DocumentEdits edits) {
    edits.range_grants = grants;
    ooxml::Package package(*data);
    OfficeDocument model;
    std::map<std::string, std::string> parts;
    if (!package.Load() || package.signed_package || !ooxml::ReadModel(package, model, std::move(edits), parts)) return false;
    inserted_word_rows = std::move(model.inserted_word_rows);
    for (const auto& name : package.removed_parts) data->parts.erase(name);
    for (auto& [name, bytes] : parts) {
      auto& part = data->parts[name];
      if ((!data->archive_source || data->replaced_parts.contains(name)) && part == bytes) continue;
      if (data->archive_source) data->replaced_parts.insert(name);
      changed = true;
      part = std::move(bytes);
    }
    return true;
  };
  if (!changes.empty() && !apply(std::move(changes))) return nullptr;
  std::optional<size_t> edited_slide;
  if (!action.slide_objects.slides.empty()) edited_slide = action.slide_objects.slides.back().section;
  if (action.note_text && action.note_text->first.kind == NoteKind::kSpeaker)
    edited_slide = action.note_text->first.id;
  if (action.slide_outline_collapse) edited_slide = action.slide_outline_collapse->first;
  if (action.slide_action) {
    const auto& edit = *action.slide_action;
    edited_slide = edit.kind == DocumentEdits::SlideAction::Kind::kMove ? edit.destination : edit.slide;
  }
  auto sheet_action = action.sheet_action;
  bool moved_sheet = sheet_action && sheet_action->kind == DocumentEdits::SheetAction::Kind::kMove;
  const bool reordered_chapters = !action.chapter_moves.empty();
  const bool refreshed_contents = action.toc.has_value();
  const bool refreshed_pivots = action.refresh_pivots;
  const auto filter_sheet = action.filter ? std::optional(action.filter->sheet) : std::nullopt;
  const bool created_table = action.new_sheet_table.has_value();
  const auto extended = action.extend_table;
  const auto pivot_sheet = action.pivot_sheet;
  changed = false;
  if ((!action.empty() || (tab_actions.empty() && decisions.empty())) && !apply(std::move(action))) return nullptr;
  for (const auto& decision : decisions) {
    if (!apply(DocumentEdits::ReviewRevision(decision))) return nullptr;
  }
  for (auto& tab : tab_actions) {
    DocumentEdits step;
    if (auto* sheet = std::get_if<DocumentEdits::SheetAction>(&tab)) {
      moved_sheet |= sheet->kind == DocumentEdits::SheetAction::Kind::kMove;
      sheet_action = *sheet;
      step.sheet_action = std::move(*sheet);
    } else {
      auto& slide = std::get<DocumentEdits::SlideAction>(tab);
      edited_slide = slide.kind == DocumentEdits::SlideAction::Kind::kMove ? slide.destination : slide.slide;
      step.slide_action = std::move(slide);
    }
    if (!apply(std::move(step))) return nullptr;
  }
  auto result = std::make_unique<OfficeDocument>();
  if (!changed) return result;
  std::map<std::string, std::string> unused;
  ooxml::Package package(*data);
  DocumentEdits session;
  session.range_grants = grants;
  if (!package.Load() || !ooxml::ReadModel(package, *result, std::move(session), unused)) return nullptr;
  if (result->format == "pptx") ReadBulletSizes(*data, *result);
  result->snapshot = std::move(data);
  if (result->format == "xlsx") result->IndexFormulaDependencies();
  if (!reordered_chapters && !refreshed_contents) result->inserted_word_rows = std::move(inserted_word_rows);
  result->updated_contents = refreshed_contents;
  result->chapters_reordered = reordered_chapters;
  if (sheet_action && sheet_action->kind == DocumentEdits::SheetAction::Kind::kCustomView) {
    result->applied_custom_view = true;
    result->editor_sheet = result->opening_sheet;
  } else if (sheet_action && sheet_action->kind != DocumentEdits::SheetAction::Kind::kHide)
    result->editor_sheet = sheet_action->kind == DocumentEdits::SheetAction::Kind::kMove ?
        sheet_action->destination : sheet_action->sheet;
  if (edited_slide) result->opening_sheet = edited_slide;
  if (filter_sheet) result->opening_sheet = filter_sheet;
  if (pivot_sheet) result->opening_sheet = pivot_sheet;
  if (extended) result->opening_sheet = extended->first;
  if ((refreshed_pivots || filter_sheet || created_table || extended || moved_sheet) && !result->manual_calculation) result->RecalculateWorkbook(true);
  ++result->calculation_generation_;
  return result;
}

SaveResult OfficeDocument::Write(std::shared_ptr<const PackageData> snapshot, base::FilePath source,
                                base::FilePath destination, std::string expected_digest,
                                DocumentEdits changes, WordFieldValues fields, bool refresh_file_name) {
  if (destination.empty()) return {};
  const auto display_path = base::MakeAbsoluteFilePathNoResolveSymbolicLinks(destination).value_or(destination);
  auto existing = base::MakeAbsoluteFilePath(destination);
  if (!existing.empty()) destination = existing;
  struct stat src, dst;
  const bool same = !source.empty() && (source == destination ||
      (!existing.empty() && base::MakeAbsoluteFilePath(source) == existing) ||
      (stat(source.value().c_str(), &src) == 0 && stat(destination.value().c_str(), &dst) == 0 &&
       src.st_dev == dst.st_dev && src.st_ino == dst.st_ino));
  if (same && changes.require_new_destination) return {};
  auto expected = same ? std::optional(expected_digest) : Digest(destination);
  if (!expected) return {};
  std::map<std::string, std::string> replacements;
  std::set<std::string> removed;
  base::Time word_save_time;
  std::optional<uint64_t> revision;
  if (!changes.empty() || !fields.empty() || refresh_file_name || changes.previous_word_revision) {
    OfficeDocument model;
    model.path = display_path;
    model.word_revision = changes.previous_word_revision;
    ooxml::Package package(*snapshot);
    if (!package.Load() || package.signed_package) return {};
    if (ooxml::ContentType(package, package.main, "wordprocessingml.document.main"))
      model.last_word_save = word_save_time = base::Time::Now();
    if (!ooxml::ReadModel(package, model, std::move(changes), replacements, fields)) return {};
    revision = model.word_revision;
    removed = std::move(package.removed_parts);
  }
  base::FilePath temp;
  if (!base::CreateTemporaryFileInDir(destination.DirName(), &temp)) return {};
  base::ScopedClosureRunner cleanup(base::BindOnce([](base::FilePath p) { base::DeleteFile(p); }, temp));
  if (!Pack(temp, *snapshot, replacements, removed)) return {};
  auto digest = Digest(temp);
  base::ScopedFD directory(open(destination.DirName().value().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (!digest || !directory.is_valid() || flock(directory.get(), LOCK_EX) != 0) return {};
  auto current = Digest(destination);
  if (!current) return {};
  if (current != expected) return {{}, true};
  int mode = 0;
  if (!current->empty() && (!base::GetPosixFilePermissions(destination, &mode) ||
                            !base::SetPosixFilePermissions(temp, mode & 0777))) return {};
  if (!base::ReplaceFile(temp, destination, nullptr)) return {};
  return {std::move(*digest), false, word_save_time, revision};
}

namespace ooxml {
namespace {
std::string Resolve(std::string_view source, std::string_view target) {
  if (target.empty() || target.starts_with("//") || target.find_first_of("\\:?#") != target.npos)
    return {};
  auto slash = source.rfind('/');
  std::string path;
  if (target.front() == '/') target.remove_prefix(1);
  else if (slash != source.npos) path = source.substr(0, slash + 1);
  path += target;
  std::vector<std::string_view> pieces;
  std::string_view remaining(path);
  while (!remaining.empty()) {
    size_t end = remaining.find('/');
    auto piece = remaining.substr(0, end);
    if (piece == "..") {
      if (pieces.empty()) return {};
      pieces.pop_back();
    } else if (piece != ".") {
      if (piece.empty()) return {};
      pieces.push_back(piece);
    }
    if (end == remaining.npos) break;
    remaining.remove_prefix(end + 1);
  }
  return base::JoinString(pieces, "/");
}
}  // namespace

bool Relationship::Is(std::string_view role) const {
  size_t slash = type.rfind('/');
  return !external && slash != type.npos && std::string_view(type).substr(slash + 1) == role &&
         Namespace(std::string_view(type).substr(0, slash)) == Ns::kOfficeRel;
}
Package::Package(const PackageData& d) : data(d) {}
Package::~Package() = default;

std::unique_ptr<PackageData> Package::OpenEmbedded(const std::string& bytes) {
  auto embedded = std::make_unique<PackageData>();
  embedded->original = bytes;
  if (!UnpackBytes(*embedded, true)) return {};
  return embedded;
}
Node* Package::Part(const std::string& path, bool opening_sheet) {
  if (!unsupported_part.empty() && path == unsupported_part) return nullptr;
  if (auto it = xml.find(path); it != xml.end()) return it->second->root;
  if (!data->parts.contains(path)) return nullptr;
  const size_t size = data->PartSize(path);
  if (size > (32u << 20) || size > (96u << 20) - xml_bytes_) return nullptr;
  std::string storage;
  const auto* bytes = data->ReadPart(path, storage);
  if (!bytes) return nullptr;
  xml_bytes_ += size;
  const bool large_sheet = size >= (1u << 20) &&
      Type(path) == "application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml";
  auto part = XmlPart::Parse(*bytes, 800000 - xml_nodes_, large_sheet, opening_sheet,
                             path == main ? &main_depth_exceeded : nullptr);
  if (!part || !part->root) return nullptr;
  xml_nodes_ += part->nodes;
  Node* root = part->root;
  const bool check_required = part->has_must_understand;
  xml.emplace(path, std::move(part));
  if (check_required) {
    Relationships relations;
    if (!ReadLinks(path, relations)) relations.clear();
    if (!CheckRequiredMarkup(*root, *this, relations)) {
      if (unsupported_part.empty()) unsupported_part = path;
      return nullptr;
    }
  }
  return root;
}
bool Package::ReadWorksheetRows(const std::string& path, Node& sheet_data, bool retain, WorksheetRowVisitor visit,
                                std::optional<base::span<const size_t>> selected) {
  auto& part = *xml.at(path);
  std::string storage;
  const auto* bytes = data->ReadPart(path, storage);
  const size_t other_nodes = xml_nodes_ - part.nodes;
  if (!bytes || !part.ReadRows(*bytes, sheet_data, retain, visit, 800000 - other_nodes, selected)) return false;
  xml_nodes_ = other_nodes + part.nodes;
  return true;
}
std::string Package::FindPart(const std::string& path) const {
  auto found = names_.find(base::ToLowerASCII(path));
  return found == names_.end() ? std::string() : found->second;
}

bool Package::AddPart(const std::string& path, std::string bytes, const std::string& type) {
  auto key = base::ToLowerASCII(path);
  if (names_.contains(key) || overrides_.contains(key) || bytes.size() > (32u << 20) ||
      bytes.size() > (96u << 20) - xml_bytes_) return false;
  auto part = XmlPart::Parse(bytes, 800000 - xml_nodes_);
  if (!part || !part->root) return false;
  xml_bytes_ += bytes.size();
  xml_nodes_ += part->nodes;
  xml.emplace(path, std::move(part));
  names_.emplace(key, path);
  if (Type(path) != type) {
    auto* entry = Part("[Content_Types].xml")->Add("Override");
    entry->SetAttr("PartName", "/" + path);
    entry->SetAttr("ContentType", type);
    overrides_[key] = type;
  }
  return true;
}

bool Package::RegisterBinaryPart(const std::string& path, const std::string& type) {
  const auto key = base::ToLowerASCII(path);
  if (!names_.emplace(key, path).second || overrides_.contains(key)) return false;
  if (Type(path) != type) {
    auto* entry = Part("[Content_Types].xml")->Add("Override");
    entry->SetAttr("PartName", "/" + path);
    entry->SetAttr("ContentType", type);
    overrides_[key] = type;
  }
  return true;
}

std::string Package::Type(const std::string& path) const {
  auto name = base::ToLowerASCII(path);
  if (auto it = overrides_.find(name); it != overrides_.end()) return it->second;
  size_t dot = name.rfind('.');
  if (dot != name.npos) {
    auto it = defaults_.find(name.substr(dot + 1));
    if (it != defaults_.end()) return it->second;
  }
  return {};
}
std::string Package::RelationshipPart(const std::string& source) const {
  const size_t start = source.rfind('/') + 1;
  return FindPart(source.substr(0, start) + "_rels/" + source.substr(start) + ".rels");
}

bool Package::ReadLinks(const std::string& source, Relationships& links) {
  const auto file = RelationshipPart(source);
  if (file.empty()) return !source.empty();
  if (Type(file) != "application/vnd.openxmlformats-package.relationships+xml") return false;
  auto* root = Part(file);
  if (!root || !root->Is(Ns::kPackageRel, "Relationships")) return false;
  for (auto* rel : root->All(Ns::kPackageRel, "Relationship")) {
    auto id = rel->Attr("Id");
    auto mode = rel->Attr("TargetMode");
    Relationship link{rel->Attr("Type"), rel->Attr("Target"), mode == "External"};
    if (id.empty() || link.type.empty() || link.target.empty() ||
        (!mode.empty() && mode != "Internal" && mode != "External")) return false;
    if (!link.external && !(link.Is("hyperlink") && link.target.starts_with('#'))) {
      auto name = Resolve(source, link.target);
      auto it = names_.find(base::ToLowerASCII(name));
      link.target = it == names_.end() ? "" : it->second;
    }
    if (!links.emplace(id, std::move(link)).second) return false;
  }
  return true;
}
bool Package::Load() {
  for (const auto& [path, data_bytes] : data->parts) {
    auto key = base::ToLowerASCII(path);
    if (!names_.emplace(key, path).second) return false;
    if (key.starts_with("_xmlsignatures/")) signed_package = true;
  }
  auto* types = Part("[Content_Types].xml");
  if (!types || !types->Is(Ns::kTypes, "Types")) return false;
  for (const auto& child : types->children) {
    auto mime = base::ToLowerASCII(child->Attr("ContentType"));
    if (child->Is(Ns::kTypes, "Default")) {
      auto ext = base::ToLowerASCII(child->Attr("Extension"));
      if (ext.empty() || mime.empty() || !defaults_.emplace(ext, mime).second) return false;
    } else if (child->Is(Ns::kTypes, "Override")) {
      auto path = base::ToLowerASCII(child->Attr("PartName"));
      if (!path.starts_with('/') || mime.empty() || !overrides_.emplace(path.substr(1), mime).second)
        return false;
    }
  }
  Relationships links;
  if (!ReadLinks("", links)) return false;
  for (const auto& [id, rel] : links) {
    if (rel.type == "http://schemas.openxmlformats.org/package/2006/relationships/digital-signature/origin")
      signed_package = true;
    if (rel.Is("officeDocument")) {
      if (!main.empty() || rel.target.empty()) return false;
      main = rel.target;
    }
  }
  return !main.empty();
}
}  // namespace ooxml
}  // namespace croffice
