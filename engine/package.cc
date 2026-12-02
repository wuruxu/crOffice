#include "crOffice/engine/package.h"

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
#include "base/functional/callback_helpers.h"
#include "base/functional/bind.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/synchronization/lock.h"
#include "crOffice/engine/metafile.h"
#include "crypto/hash.h"
#include "libcr/svg/svg_decoder.h"
#include "third_party/skia/experimental/rust_jpeg/decoder/SkJpegRustDecoder.h"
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
  return archive ? archive->Size(path) : parts.at(path).size();
}
const std::string* PackageData::ReadPart(const std::string& path, std::string& storage) const {
  auto part = parts.find(path);
  if (part == parts.end()) return nullptr;
  if (archive) return archive->Read(path, storage) ? &storage : nullptr;
  return &part->second;
}
namespace {
constexpr size_t kArchiveLimit = 256u << 20;
constexpr size_t kExpandedLimit = 384u << 20;

bool Unpack(const base::FilePath& source, PackageData& data) {
  if (source.empty()) {
    data.parts = {
      {"[Content_Types].xml", R"(<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types"><Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/><Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/></Types>)"},
      {"_rels/.rels", R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships"><Relationship Id="rId1" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument" Target="word/document.xml"/></Relationships>)"},
      {"word/document.xml", R"(<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"><w:body><w:p/><w:sectPr><w:pgSz w:w="11906" w:h="16838"/><w:pgMar w:top="1440" w:bottom="1440" w:left="1440" w:right="1440" w:header="720" w:footer="720" w:gutter="0"/></w:sectPr></w:body></w:document>)"}
    };
    return true;
  }
  zip::ZipReader zip;
  if (!base::ReadFileToStringWithMaxSize(source, &data.original, kArchiveLimit) ||
      !zip.OpenFromString(data.original)) return false;
  if (base::EqualsCaseInsensitiveASCII(source.Extension(), ".pptx"))
    data.archive = std::make_unique<PresentationArchive>(data.original);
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
  const bool png = SkPngRustDecoder::IsPng(bytes.data(), bytes.size());
  const bool gif = SkGifDecoder::IsGif(bytes.data(), bytes.size());
  if (!png && !gif && !SkJpegRustDecoder::IsJpeg(bytes.data(), bytes.size())) return nullptr;
  auto stream = std::make_unique<SkMemoryStream>(bytes.data(), bytes.size(), false);
  SkCodec::Result status;
  auto codec = png ? SkPngRustDecoder::Decode(std::move(stream), &status)
                   : gif ? SkGifDecoder::Decode(std::move(stream), &status) : SkJpegRustDecoder::Decode(std::move(stream), &status);
  return status == SkCodec::kSuccess ? std::move(codec) : nullptr;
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
                                                     PreviewCallback preview) {
  auto data = std::make_shared<PackageData>();
  if (!Unpack(source, *data)) return nullptr;
  auto document = std::make_unique<OfficeDocument>();
  ooxml::Package package(*data);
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
  if (!ooxml::ReadModel(package, *document, {}, unused)) return nullptr;
  if (document->format == "xlsx") document->RecalculateVolatileDatesOnOpen();
  if (document->format == "pptx") ReadBulletSizes(*data, *document);
  document->digest = base::HexEncode(crypto::hash::Sha256(data->original));
  document->snapshot = std::move(data);
  document->path = source;
  return document;
}

std::unique_ptr<OfficeDocument> OfficeDocument::ApplyPackageAction(std::shared_ptr<const PackageData> source,
    DocumentEdits changes, DocumentEdits action) {
  if (!source || source->archive) return nullptr;
  auto data = std::make_shared<PackageData>();
  data->parts = source->parts;
  // Read the action against a snapshot containing all pending cell or text edits.
  bool changed = false;
  auto apply = [&](DocumentEdits edits) {
    ooxml::Package package(*data);
    OfficeDocument model;
    std::map<std::string, std::string> parts;
    if (!package.Load() || package.signed_package || !ooxml::ReadModel(package, model, std::move(edits), parts)) return false;
    for (const auto& name : package.removed_parts) data->parts.erase(name);
    for (auto& [name, bytes] : parts) {
      auto& part = data->parts[name];
      if (part == bytes) continue;
      changed = true;
      part = std::move(bytes);
    }
    return true;
  };
  if (!changes.empty() && !apply(std::move(changes))) return nullptr;
  const bool refreshed_contents = action.toc.has_value();
  const bool refreshed_pivots = action.refresh_pivots;
  const auto filter_sheet = action.filter ? std::optional(action.filter->sheet) : std::nullopt;
  const auto extended = action.extend_table;
  changed = false;
  if (!apply(std::move(action))) return nullptr;
  auto result = std::make_unique<OfficeDocument>();
  if (!changed) return result;
  std::map<std::string, std::string> unused;
  ooxml::Package package(*data);
  if (!package.Load() || !ooxml::ReadModel(package, *result, {}, unused)) return nullptr;
  result->snapshot = std::move(data);
  result->updated_contents = refreshed_contents;
  if (filter_sheet) result->opening_sheet = filter_sheet;
  if (extended) result->opening_sheet = extended->first;
  if (refreshed_pivots || ((filter_sheet || extended) && !result->manual_calculation)) result->RecalculateWorkbook();
  ++result->calculation_generation_;
  return result;
}

SaveResult OfficeDocument::Write(std::shared_ptr<const PackageData> snapshot, base::FilePath source,
                                base::FilePath destination, std::string expected_digest,
                                DocumentEdits changes, WordFieldValues fields) {
  if (destination.empty()) return {};
  auto existing = base::MakeAbsoluteFilePath(destination);
  if (!existing.empty()) destination = existing;
  struct stat src, dst;
  const bool same = !source.empty() && (source == destination ||
      (!existing.empty() && base::MakeAbsoluteFilePath(source) == existing) ||
      (stat(source.value().c_str(), &src) == 0 && stat(destination.value().c_str(), &dst) == 0 &&
       src.st_dev == dst.st_dev && src.st_ino == dst.st_ino));
  auto expected = same ? std::optional(expected_digest) : Digest(destination);
  if (!expected) return {};
  std::map<std::string, std::string> replacements;
  std::set<std::string> removed;
  if (!changes.empty() || !fields.empty()) {
    OfficeDocument model;
    ooxml::Package package(*snapshot);
    if (!package.Load() || package.signed_package ||
        !ooxml::ReadModel(package, model, std::move(changes), replacements, fields)) return {};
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
  return {std::move(*digest), false};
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
Node* Package::Part(const std::string& path, bool opening_sheet) {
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
  auto part = XmlPart::Parse(*bytes, 800000 - xml_nodes_, large_sheet, opening_sheet);
  if (!part || !part->root) return nullptr;
  xml_nodes_ += part->nodes;
  Node* root = part->root;
  xml.emplace(path, std::move(part));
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
