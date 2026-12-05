#include "crOffice/engine/word_fonts.h"

#include <fontconfig/fontconfig.h>

#include <bit>
#include <set>

#include "base/compiler_specific.h"
#include "base/containers/span.h"
#include "base/files/file_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "crOffice/engine/embedded_font.rs.h"
#include "crOffice/engine/model.h"
#include "skia/ext/font_utils.h"
#include "third_party/ots/src/include/ots-memory-stream.h"
#include "third_party/skia/include/core/SkFontMgr.h"
#include "ui/gfx/linux/fontconfig_util.h"

namespace croffice {
namespace {
bool HasFamily(const WordFonts* fonts, const std::string& name) {
  if (fonts && fonts->families.contains(base::ToLowerASCII(name))) return true;
  auto face = skia::DefaultFontMgr()->matchFamilyStyle(name.c_str(), SkFontStyle());
  if (!face) return false;
  SkString family;
  face->getFamilyName(&family);
  if (base::EqualsCaseInsensitiveASCII(name, family.c_str())) return true;
  sk_sp<SkTypeface::LocalizedStrings> aliases(face->createFamilyNameIterator());
  SkTypeface::LocalizedString alias;
  while (aliases && aliases->next(&alias)) {
    if (base::EqualsCaseInsensitiveASCII(name, alias.fString.c_str())) return true;
  }
  return false;
}
struct FontProfile {
  std::array<uint8_t, 10> panose{};
  std::array<uint32_t, 6> coverage{};
  std::optional<bool> fixed;
};

std::vector<std::pair<std::string, FontProfile>> InstalledProfiles() {
  std::vector<std::pair<std::string, FontProfile>> result;
  // The Linux Skia FCI backend matches named families but aborts on enumeration.
  gfx::ScopedFcPattern query(FcPatternCreate());
  std::unique_ptr<FcObjectSet, decltype(&FcObjectSetDestroy)> fields(
      FcObjectSetBuild(FC_FAMILY, nullptr), FcObjectSetDestroy);
  if (!query || !fields) return result;
  std::unique_ptr<FcFontSet, decltype(&FcFontSetDestroy)> fonts(
      FcFontList(nullptr, query.get(), fields.get()), FcFontSetDestroy);
  if (!fonts || fonts->nfont <= 0) return result;
  std::set<std::string> families;
  // SAFETY: FcFontList owns an array of nfont patterns until fonts is destroyed.
  for (auto* pattern : UNSAFE_BUFFERS(base::span(fonts->fonts, static_cast<size_t>(fonts->nfont)))) {
    auto name = gfx::GetFontName(pattern);
    if (!name.empty()) families.insert(std::move(name));
  }
  auto manager = skia::DefaultFontMgr();
  for (const auto& name : families) {
    auto type = manager->matchFamilyStyle(name.c_str(), SkFontStyle());
    if (!type) continue;
    // OS/2 stores the PANOSE classification and Unicode/code-page bitfields in big endian.
    std::array<uint8_t, 86> data{};
    size_t size = type->getTableData(SkSetFourByteTag('O', 'S', '/', '2'), 0, data.size(), data.data());
    if (size < 58) continue;
    auto& profile = result.emplace_back(name, FontProfile{}).second;
    profile.fixed = type->isFixedPitch();
    std::copy_n(data.begin() + 32, 10, profile.panose.begin());
    for (size_t k = 0; k < profile.coverage.size(); ++k) {
      const size_t pos = k < 4 ? 42 + k * 4 : 78 + (k - 4) * 4;
      if (pos + 4 <= size) for (size_t j = pos; j < pos + 4; ++j)
        profile.coverage[k] = (profile.coverage[k] << 8) | data[j];
    }
  }
  return result;
}
int FontDistance(const FontProfile& requested, const FontProfile& candidate) {
  int score = 0;
  for (size_t i = 0; i < requested.coverage.size(); ++i)
    score += 1000 * std::popcount(requested.coverage[i] & ~candidate.coverage[i]);
  if (requested.fixed && requested.fixed != candidate.fixed) score += 500;
  for (size_t i = 0; i < requested.panose.size(); ++i) {
    const int expected = requested.panose[i], actual = candidate.panose[i];
    if (expected > 1 && actual != expected)
      score += (i == 0 ? 25 : 1) * (actual < 2 ? 20 : std::abs(actual - expected));
  }
  return score;
}
}  // namespace

std::string WordFonts::MathFamily(const WordFonts* fonts, const std::string& requested) {
  const auto& name = fonts ? fonts->ResolveFamily(requested) : requested;
  if (!name.empty() && HasFamily(fonts, name)) return name;
  for (const char* fallback : {"Cambria Math", "STIX Two Math", "Latin Modern Math"}) {
    if (name != fallback && HasFamily(fonts, fallback)) return fallback;
  }
  return "serif";
}

std::shared_ptr<WordFonts> WordFonts::Read(ooxml::Package& package, const std::string& table) {
  using namespace ooxml;
  auto* root = package.Part(table);
  Relationships links;
  if (!root || !package.ReadLinks(table, links)) return {};
  auto fonts = std::make_shared<WordFonts>();
  std::map<std::pair<std::string, std::string>, Face> parts;
  const bool slides = root->Is(P, "presentation");
  if (slides) root = root->First(P, "embeddedFontLst");
  if (!root) return {};
  const auto ns = slides ? P : W;
  const auto tags = slides ? std::array{"regular", "bold", "italic", "boldItalic"} :
                             std::array{"embedRegular", "embedBold", "embedItalic", "embedBoldItalic"};
  size_t remaining = 64 << 20;
  for (auto* font : root->All(ns, slides ? "embeddedFont" : "font")) {
    const auto family = base::ToLowerASCII(slides ? Attr(font->First(P, "font"), "typeface") : font->Attr("name", W));
    if (family.empty()) continue;
    for (size_t i = 0; i < tags.size(); ++i) {
      auto* embed = font->First(ns, tags[i]);
      if (!embed) continue;
      auto rel = links.find(embed->Attr("id", Ns::kOfficeRel));
      if (rel == links.end() || !rel->second.Is("font")) continue;
      auto& part = rel->second.target;
      auto guid = embed->Attr("fontKey", W);
      auto key = std::pair{part, guid};
      if (auto existing = parts.find(key); existing != parts.end()) {
        fonts->families[family][i] = existing->second;
        continue;
      }
      size_t size = package.data->PartSize(part);
      if (size < 32 || size > std::min<size_t>(remaining, 16 << 20)) continue;
      std::string scratch;
      const auto* input = package.data->ReadPart(part, scratch);
      if (!input || input->size() != size) continue;
      std::string bytes = *input;
      remaining -= size;
      if (slides && size >= 36 && bytes[34] == 0x4c && bytes[35] == 0x50 &&
          !bytes.starts_with(std::string_view("\0\1\0\0", 4)) && !bytes.starts_with("OTTO")) {
        auto decoded = croffice::fonts::decode_eot({reinterpret_cast<const uint8_t*>(bytes.data()), size});
        if (decoded.empty() || decoded.size() > (32u << 20) || decoded.size() > size + remaining) continue;
        if (decoded.size() > size) remaining -= decoded.size() - size;
        bytes.assign(reinterpret_cast<const char*>(decoded.data()), decoded.size());
      } else if (!slides && package.Type(part) == "application/vnd.openxmlformats-officedocument.obfuscatedfont") {
        std::erase_if(guid, [](char c) { return c == '-' || c == '{' || c == '}'; });
        std::array<uint8_t, 16> mask;
        if (!base::HexStringToSpan(guid, mask)) continue;
        for (size_t j = 0; j < 32; ++j) bytes[j] ^= mask[15 - j % 16];
      }
      ots::ExpandingMemoryStream output(bytes.size(), 32 << 20);
      ots::OTSContext sanitizer;
      if (!sanitizer.Process(&output, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size())) continue;
      if (!fonts->directory.IsValid() && !fonts->directory.CreateUniqueTempDir()) return {};
      auto file = fonts->directory.GetPath().AppendASCII(base::NumberToString(parts.size()) + ".ttf");
      if (!base::WriteFile(file, std::string_view(static_cast<const char*>(output.get()), output.Tell()))) continue;
      auto face = skia::DefaultFontMgr()->makeFromFile(file.value().c_str());
      if (!face) continue;
      fonts->families[family][i] = parts.emplace(std::move(key), Face{file, std::move(face)}).first->second;
    }
  }
  if (slides) return parts.empty() ? nullptr : fonts;
  std::optional<std::vector<std::pair<std::string, FontProfile>>> installed;
  std::map<std::tuple<std::array<uint8_t, 10>, std::array<uint32_t, 6>, std::optional<bool>>, std::string> matches;
  // Word uses the complete altName as a single family, including commas.
  for (auto* font : root->All(W, "font")) {
    auto name = font->Attr("name", W), alt = Attr(font->First(W, "altName"), "val", W);
    if (name.empty() || HasFamily(fonts.get(), name)) continue;
    if (!alt.empty() && HasFamily(fonts.get(), alt)) {
      fonts->substitutes.emplace(base::ToLowerASCII(name), std::move(alt));
      continue;
    }
    FontProfile profile;
    const auto pitch = Attr(font->First(W, "pitch"), "val", W);
    if (pitch == "fixed" || pitch == "variable") profile.fixed = pitch == "fixed";
    if (!base::HexStringToSpan(Attr(font->First(W, "panose1"), "val", W), profile.panose)) profile.panose = {};
    const auto family = Attr(font->First(W, "family"), "val", W);
    if (profile.panose[0] < 2) {
      if (family == "script") profile.panose[0] = 3;
      else if (family == "decorative") profile.panose[0] = 4;
      else if (family == "roman" || family == "swiss" || family == "modern") {
        profile.panose[0] = 2;
        profile.panose[1] = family == "swiss" ? 11 : family == "roman" ? 2 : 0;
      }
    }
    constexpr std::array fields{"usb0","usb1","usb2","usb3","csb0","csb1"};
    for (size_t i = 0; i < fields.size(); ++i)
      base::HexStringToUInt(Attr(font->First(W, "sig"), fields[i], W), &profile.coverage[i]);
    if (!profile.fixed && !profile.panose[0] && !std::ranges::any_of(profile.coverage, [](auto v) { return v != 0; })) continue;
    auto key = std::tuple(profile.panose, profile.coverage, profile.fixed);
    if (!installed) installed = InstalledProfiles();
    if (installed->empty()) continue;
    auto cached = matches.find(key);
    if (cached == matches.end()) {
      if (matches.size() >= 1024) continue;
      const auto best = std::ranges::min_element(*installed, {}, [&](const auto& item) { return FontDistance(profile, item.second); });
      cached = matches.emplace(key, best->first).first;
    }
    fonts->substitutes.emplace(base::ToLowerASCII(name), cached->second);
  }
  return parts.empty() && fonts->substitutes.empty() ? nullptr : fonts;
}

void WordFonts::ReadDrawingSubstitutes(const ooxml::Package& package) {
  using namespace ooxml;
  std::map<std::string, FontProfile> requested;
  auto visit = [&](auto&& self, const Node& node) -> void {
    if (node.Is(A, "buFont") || node.Is(A, "latin") || node.Is(A, "ea") || node.Is(A, "cs")) {
      auto family = base::ToLowerASCII(node.Attr("typeface"));
      if (family.empty() || family.starts_with('+') || (requested.size() >= 1024 && !requested.contains(family))) return;
      const auto pitch = node.Attr("pitchFamily"), panose = node.Attr("panose");
      if (pitch.empty() && panose.empty()) return;
      auto& profile = requested[family];
      int bits;
      if (base::StringToInt(pitch, &bits) && bits >= 0 && bits <= 255) {
        if ((bits & 3) == 1 || (bits & 3) == 2) profile.fixed = (bits & 3) == 1;
        if (!profile.panose[0] && ((bits >> 4) == 1 || (bits >> 4) == 2)) {
          profile.panose[0] = 2;
          profile.panose[1] = (bits >> 4) == 1 ? 2 : 11;
        }
      }
      std::array<uint8_t, 10> decoded;
      if (base::HexStringToSpan(panose, decoded) && decoded.front() >= 2) profile.panose = decoded;
      // OS/2 Unicode range bits for kana, hangul, and CJK ideographs.
      if (node.Is(A, "ea")) profile.coverage[1] |= 1u << (59 - 32);
      const auto charset = node.Attr("charset");
      if (charset == "2") profile.coverage[4] |= 1u << 31;
      if (charset == "128") profile.coverage[1] |= 3u << (49 - 32);
      if (charset == "129") profile.coverage[1] |= 1u << (56 - 32);
      return;
    }
    for (const auto& child : node.children) self(self, *child);
  };
  for (const auto& [path, part] : package.xml) if (part && part->root) visit(visit, *part->root);
  std::optional<std::vector<std::pair<std::string, FontProfile>>> installed;
  for (const auto& [family, profile] : requested) {
    if ((!profile.fixed && !profile.panose[0] && !profile.coverage[1] && !profile.coverage[4]) || HasFamily(this, family)) continue;
    if (!installed) installed = InstalledProfiles();
    auto best = std::ranges::min_element(*installed, {}, [&](const auto& item) { return FontDistance(profile, item.second); });
    if (best != installed->end()) substitutes.emplace(family, best->first);
  }
}

const std::string& WordFonts::ResolveFamily(const std::string& family) const {
  auto it = substitutes.find(base::ToLowerASCII(family));
  return it == substitutes.end() ? family : it->second;
}

sk_sp<SkTypeface> WordFonts::Match(const std::string& family, bool bold, bool italic) const {
  auto found = families.find(base::ToLowerASCII(ResolveFamily(family)));
  if (found == families.end()) return {};
  return found->second[(italic ? 2 : 0) + (bold ? 1 : 0)].typeface;
}
}  // namespace croffice
