#include "crOffice/word_ai_feedback.h"

#include <algorithm>
#include <cmath>
#include <tuple>
#include <utility>

#include "cc/paint/paint_flags.h"
#include "crOffice/office_document.h"
#include "crOffice/grit/croffice_strings.h"
#include "third_party/abseil-cpp/absl/hash/hash.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/color/color_id.h"
#include "ui/color/color_provider.h"
#include "ui/compositor/layer.h"
#include "ui/events/event.h"
#include "ui/gfx/animation/animation.h"
#include "ui/gfx/canvas.h"
#include "ui/gfx/font_list.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/view_class_properties.h"

namespace croffice {
namespace {

size_t FormatSignature(const Block& b) {
  size_t signature = absl::HashOf(b.style, b.alignment, b.EffectiveCellAlignment(), b.edited_cell_fill.value_or(b.ParagraphPaper()),
                                  b.space_before, b.space_after, b.line);
  size_t end = 0;
  std::optional<size_t> previous;
  for (const auto& r : b.runs) {
    if (r.text.empty()) continue;
    const size_t style = absl::HashOf(r.bold, r.italic, r.complex_bold, r.complex_italic, r.family, r.east_asian_family,
        r.half_points, r.rgb, r.underline, r.strike, r.highlight, r.baseline);
    if (previous != style) signature = absl::HashOf(signature, end, style);
    previous = style;
    end += r.text.size();
  }
  return signature;
}

int MatchScore(const std::vector<WordFeedbackCell>& a, const std::vector<WordFeedbackCell>& b) {
  if (b.front().inserted) return 0;
  if ((a.front().column < 0) != (b.front().column < 0)) return 0;
  int matches = 0;
  for (size_t i = 0; i < std::min(a.size(), b.size()); ++i)
    if (a[i].column == b[i].column && a[i].text == b[i].text) ++matches;
  return 1 + 4 * matches + (size_t(matches) == a.size() && a.size() == b.size() ? 8 : 0);
}
}  // namespace

WordFeedbackRows CaptureWordFeedback(const OfficeDocument& doc, base::span<const size_t> blocks,
                                     const std::set<std::pair<size_t, int>>& inserted) {
  WordFeedbackRows rows;
  std::tuple<int, uint64_t, size_t, int> last;
  for (size_t id : blocks) {
    const Block& b = doc.blocks[id];
    const bool table = b.table_id >= 0 || b.inserted_table;
    const auto key = std::tuple{b.table_id, b.inserted_table, b.formula_table, b.row};
    if (rows.empty() || !table || key != last) rows.emplace_back();
    rows.back().push_back({id, table ? b.column : -1, absl::HashOf(b.Text()), FormatSignature(b),
                           table && inserted.contains({b.formula_table, b.formula_row})});
    last = key;
  }
  return rows;
}

std::vector<WordFeedbackChange> CompareWordFeedback(const WordFeedbackRows& before,
                                                    const WordFeedbackRows& after,
                                                    std::optional<size_t>& caret) {
  const auto original_caret = std::exchange(caret, {});
  // Align in document order. Unchanged cells in a row (such as the agenda title)
  // still identify that row when its time moves down and changes in the same edit.
  const size_t stride = after.size() + 1;
  std::vector<int> scores((before.size() + 1) * stride);
  for (size_t i = before.size(); i-- > 0;) {
    for (size_t j = after.size(); j-- > 0;) {
      const size_t k = i * stride + j;
      scores[k] = std::max({scores[k + stride], scores[k + 1],
                            MatchScore(before[i], after[j]) + scores[k + stride + 1]});
    }
  }
  std::vector<WordFeedbackChange> changes;
  size_t i = 0, j = 0;
  while (j < after.size()) {
    const auto& row = after[j];
    const size_t k = i * stride + j;
    const int match = i < before.size() ? MatchScore(before[i], row) : 0;
    if (match && scores[k] == match + scores[k + stride + 1]) {
      const auto& old = before[i++];
      std::optional<int> changed_column;
      for (size_t c = 0; c < row.size(); ++c) {
        if (c < old.size() && old[c].block == original_caret && old[c].column == row[c].column)
          caret = row[c].block;
        if (c < old.size() && row[c].column == old[c].column && row[c].text == old[c].text &&
            row[c].format == old[c].format) continue;
        const auto kind = row[c].column < 0 ? WordFeedbackChange::kParagraph : WordFeedbackChange::kCell;
        if (kind == WordFeedbackChange::kCell && changed_column == row[c].column) {
          changes.back().blocks.push_back(row[c].block);
        } else {
          changes.push_back({kind, {row[c].block}});
          changed_column = row[c].column;
        }
      }
    } else if (!row.front().inserted && i < before.size() && scores[k] == scores[k + stride]) {
      ++i;
      continue;
    } else {
      auto& change = changes.emplace_back(WordFeedbackChange{
          row.front().column < 0 ? WordFeedbackChange::kParagraph : WordFeedbackChange::kNewRow, {}});
      for (const auto& cell : row) change.blocks.push_back(cell.block);
    }
    ++j;
  }
  return changes;
}

WordAiFeedback::WordAiFeedback(base::RepeatingClosure interrupt) : interrupt_(std::move(interrupt)) {
  SetProperty(views::kViewIgnoredByLayoutKey, true);
  SetCanProcessEventsWithinSubtree(false);
  GetViewAccessibility().SetIsIgnored(true);
  SetVisible(false);
  SetPaintToLayer();
  layer()->SetFillsBoundsOpaquely(false);
}
WordAiFeedback::~WordAiFeedback() = default;

void WordAiFeedback::OnEvent(ui::Event* event) {
  switch (event->type()) {
    case ui::EventType::kKeyPressed:
    case ui::EventType::kTouchPressed:
    case ui::EventType::kMousePressed:
    case ui::EventType::kMousewheel:
    case ui::EventType::kScroll:
    case ui::EventType::kGestureScrollBegin:
      interrupt_.Run();
      break;
    default: break;
  }
}

void WordAiFeedback::Play(std::vector<Target> targets, base::OnceClosure finished, bool landing, bool visit_last) {
  Stop();
  if (targets.empty()) return;
  targets_ = std::move(targets);
  finished_ = std::move(finished);
  visit_last_ = visit_last;
  duration_ = base::Milliseconds(landing ? 550 : 1500);
  reduced_ = gfx::Animation::PrefersReducedMotion();
  started_ = base::TimeTicks::Now();
  SetVisible(true);
  SchedulePaint();
  timer_.Start(FROM_HERE, reduced_ ? duration_ : base::Milliseconds(32), this, &WordAiFeedback::Tick);
}

void WordAiFeedback::Stop() {
  timer_.Stop();
  finished_.Reset();
  targets_.clear();
  SetVisible(false);
}

void WordAiFeedback::Tick() {
  if (!IsDrawn()) { Stop(); return; }
  if (base::TimeTicks::Now() - started_ < duration_) { SchedulePaint(); return; }
  auto finished = std::move(finished_);
  Stop();
  if (finished) std::move(finished).Run();
}

void WordAiFeedback::OnPaint(gfx::Canvas* canvas) {
  if (targets_.empty()) return;
  const double t = std::clamp((base::TimeTicks::Now() - started_).InMillisecondsF() / duration_.InMillisecondsF(), 0., 1.);
  const double progress = std::min(1., t / .77);
  const size_t steps = std::min<size_t>(3, targets_.size());
  const size_t step = reduced_ ? steps - 1 : std::min(steps - 1, size_t(progress * steps));
  const size_t current = step == 2 && visit_last_ ? targets_.size() - 1 : step;
  const double opacity = reduced_ ? 1. : std::clamp((1. - t) / .23, 0., 1.);
  const SkColor accent = GetColorProvider()->GetColor(ui::kColorSysPrimary);
  cc::PaintFlags paint;
  paint.setAntiAlias(true);
  for (size_t n = 0; n < targets_.size(); ++n) {
    paint.setColor(SkColorSetA(accent, static_cast<int>((n == current ? 55 : 25) * opacity)));
    for (const auto& box : targets_[n]) canvas->DrawRoundRect(gfx::RectF(box), 4, paint);
  }
  auto mark = targets_[current].front();
  if (!reduced_ && current > 0) {
    const double phase = progress * steps - step;
    const double u = std::min(1., phase * 4);
    const auto& prev = targets_[step - 1].front();
    mark.set_origin({int(std::lerp(prev.x(), mark.x(), u)), int(std::lerp(prev.y(), mark.y(), u))});
  }
  paint.setColor(SkColorSetA(accent, static_cast<int>(255 * opacity)));
  canvas->DrawRoundRect(gfx::RectF(mark.x(), mark.y(), 3, std::min(20, mark.height())), 1.5f, paint);
  const auto label = l10n_util::GetStringUTF16(IDS_CROFFICE_AI_MARKER);
  const gfx::FontList font;
  const int width = canvas->GetStringWidth(label, font) + 12;
  gfx::Rect badge(mark.x(), mark.y() >= 21 ? mark.y() - 21 : mark.y(), width, 21);
  badge.AdjustToFit(GetLocalBounds());
  canvas->DrawRoundRect(gfx::RectF(badge), 9, paint);
  canvas->DrawStringRectWithFlags(label, font, SkColorSetA(GetColorProvider()->GetColor(ui::kColorSysOnPrimary),
      static_cast<int>(255 * opacity)), badge, gfx::Canvas::TEXT_ALIGN_CENTER);
}
BEGIN_METADATA(WordAiFeedback)
END_METADATA

}  // namespace croffice
