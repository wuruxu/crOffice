#include "crOffice/engine/word_fonts.h"

#include "base/files/file_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "crOffice/engine/model.h"
#include "skia/ext/font_utils.h"
#include "third_party/ots/src/include/ots-memory-stream.h"
#include "third_party/skia/include/core/SkFontMgr.h"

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
  constexpr std::array tags{"embedRegular", "embedBold", "embedItalic", "embedBoldItalic"};
  size_t remaining = 64 << 20;
  for (auto* font : root->All(W, "font")) {
    const auto family = base::ToLowerASCII(font->Attr("name", W));
    if (family.empty()) continue;
    for (size_t i = 0; i < tags.size(); ++i) {
      auto* embed = font->First(W, tags[i]);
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
      if (package.Type(part) == "application/vnd.openxmlformats-officedocument.obfuscatedfont") {
        std::erase_if(guid, [](char c) { return c == '-' || c == '{' || c == '}'; });
        std::array<uint8_t, 16> mask;
        if (!base::HexStringToSpan(guid, mask)) continue;
        for (size_t j = 0; j < 32; ++j) bytes[j] ^= mask[15 - j % 16];
      }
      remaining -= size;
      ots::ExpandingMemoryStream output(size, 32 << 20);
      ots::OTSContext sanitizer;
      if (!sanitizer.Process(&output, reinterpret_cast<const uint8_t*>(bytes.data()), size)) continue;
      if (!fonts->directory.IsValid() && !fonts->directory.CreateUniqueTempDir()) return {};
      auto file = fonts->directory.GetPath().AppendASCII(base::NumberToString(parts.size()) + ".ttf");
      if (!base::WriteFile(file, std::string_view(static_cast<const char*>(output.get()), output.Tell()))) continue;
      auto face = skia::DefaultFontMgr()->makeFromFile(file.value().c_str());
      if (!face) continue;
      fonts->families[family][i] = parts.emplace(std::move(key), Face{file, std::move(face)}).first->second;
    }
  }
  // Word uses the complete altName as a single family, including commas.
  for (auto* font : root->All(W, "font")) {
    auto name = font->Attr("name", W), alt = Attr(font->First(W, "altName"), "val", W);
    if (!alt.empty() && !name.empty() && !HasFamily(fonts.get(), name) && HasFamily(fonts.get(), alt))
      fonts->substitutes.emplace(base::ToLowerASCII(name), std::move(alt));
  }
  return parts.empty() && fonts->substitutes.empty() ? nullptr : fonts;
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
