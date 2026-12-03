#include "crOffice/word_page_previews.h"

#include <algorithm>
#include <utility>

#include "base/functional/bind.h"
#include "base/i18n/number_formatting.h"
#include "base/numerics/safe_conversions.h"
#include "cc/paint/paint_flags.h"
#include "crOffice/grit/croffice_strings.h"
#include "libcr/overlay_scroll_bar.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/color/color_provider.h"
#include "ui/compositor/layer.h"
#include "ui/events/event.h"
#include "ui/gfx/canvas.h"
#include "ui/gfx/font_list.h"
#include "ui/gfx/text_utils.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/controls/button/button.h"

namespace croffice {
namespace {

constexpr int kPreviewHeight = 174;
constexpr int kInset = 6;
constexpr int kSelectedBorderWidth = 2;

// A preview can contain hyperlinks and form controls from the source page.
// Its single interactive target is the page button.
void MakePreviewInert(views::View* view) {
  view->SetFocusBehavior(views::View::FocusBehavior::NEVER);
  for (views::View* child : view->children()) MakePreviewInert(child);
}

}  // namespace

class WordPagePreviews::PageButton : public views::Button {
  METADATA_HEADER(PageButton, views::Button)
 public:
  PageButton(size_t page, PressedCallback jump)
      : Button(std::move(jump)), number_(base::FormatNumber(page + 1)) {
    SetUseDefaultFillLayout(false);
    SetMirrored(false);
    SetPaintToLayer();
    layer()->SetFillsBoundsOpaquely(false);
    SetAnimateOnStateChange(true);
    SetAnimationDuration(gfx::Animation::RichAnimationDuration(base::Milliseconds(120)));
    SetRequestFocusOnPress(false);
    SetFocusBehavior(FocusBehavior::ACCESSIBLE_ONLY);
    GetViewAccessibility().SetRole(ax::mojom::Role::kListBoxOption);
    GetViewAccessibility().SetName(l10n_util::GetStringFUTF16(IDS_CROFFICE_PAGE_NUMBER, number_));
    GetViewAccessibility().SetIsLeaf(true);
  }

  void SetPage(std::unique_ptr<views::View> page) {
    if (page) {
      page->SetCanProcessEventsWithinSubtree(false);
      MakePreviewInert(page.get());
      auto old_page = page_ ? RemoveChildViewT(page_.get()) : nullptr;
      page_ = AddChildView(std::move(page));
    }
    dirty = false;
    Fit();
  }

  void Fit() {
    if (!page_) return;
    const auto paper = page_->size();
    if (paper.IsEmpty()) return;
    const float scale = std::min(float(std::max(1, width() - 4 * kInset)) / paper.width(),
                                 float(kPreviewHeight) / paper.height());
    const auto size = gfx::ScaleToRoundedSize(paper, scale);
    gfx::Transform transform;
    transform.Translate((width() - size.width()) / 2, kInset + kPreviewHeight - size.height());
    transform.Scale(scale, scale);
    if (page_->GetTransform() != transform) {
      page_->SetTransform(transform);
      if (selected_) SchedulePaint();
    }
  }

  void Select(bool selected) {
    if (selected_ == selected) return;
    selected_ = selected;
    GetViewAccessibility().SetIsSelected(selected);
    SchedulePaint();
  }

  bool dirty = true;

 private:
  void OnPaintBackground(gfx::Canvas* canvas) override {
    const auto* colors = GetColorProvider();
    const float hover = GetState() == STATE_PRESSED ? 1.f : hover_animation().GetCurrentValue();
    if (hover > 0.f) {
      const SkColor tint = colors->GetColor(ui::kColorSysStateHoverOnSubtle);
      cc::PaintFlags paint;
      paint.setAntiAlias(true);
      paint.setColor(SkColorSetA(tint, base::ClampRound(SkColorGetA(tint) * hover)));
      auto row = GetLocalBounds();
      row.Inset(2);
      canvas->DrawRoundRect(row, 8, paint);
    }
    const gfx::FontList font;
    const int caption_height = font.GetHeight() + 4;
    const gfx::Rect caption(0, kPreviewHeight + kInset + kInset / 2, width(), caption_height);
    if (selected_) {
      if (page_) {
        auto outline = page_->GetTransform().MapRect(gfx::RectF(page_->GetLocalBounds()));
        outline.Outset(kSelectedBorderWidth);
        canvas->DrawSolidFocusRect(outline, colors->GetColor(ui::kColorSysPrimary), kSelectedBorderWidth);
      }
      const int pill_width = std::min(width(), std::max(caption_height + 8,
                                                        gfx::GetStringWidth(number_, font) + 16));
      cc::PaintFlags fill;
      fill.setAntiAlias(true);
      fill.setColor(colors->GetColor(ui::kColorSysPrimaryContainer));
      canvas->DrawRoundRect(gfx::RectF((width() - pill_width) * .5f, caption.y(), pill_width,
                                       caption_height), caption_height * .5f, fill);
    }
    canvas->DrawStringRectWithFlags(number_, font,
        colors->GetColor(selected_ ? ui::kColorSysOnPrimaryContainer : ui::kColorSysOnSurface),
        caption, gfx::Canvas::TEXT_ALIGN_CENTER);
  }

  raw_ptr<views::View> page_ = nullptr;
  std::u16string number_;
  bool selected_ = false;
};
BEGIN_METADATA(WordPagePreviews, PageButton)
END_METADATA

WordPagePreviews::WordPagePreviews(Render render, base::RepeatingCallback<void(size_t)> jump)
    : ScrollView(ScrollWithLayers::kEnabled), render_(std::move(render)), jump_(std::move(jump)),
      row_height_(kPreviewHeight + 3 * kInset + gfx::FontList().GetHeight()) {
  SetFocusBehavior(FocusBehavior::ALWAYS);
  GetViewAccessibility().SetName(l10n_util::GetStringUTF16(IDS_CROFFICE_NAV_PAGES));
  SetHorizontalScrollBarMode(ScrollBarMode::kDisabled);
  SetBackgroundColor(ui::kColorSysSurface);
  SetVerticalScrollBar(libcr::OverlayScrollBar::CreateWithExpandingThumb(views::ScrollBar::Orientation::kVertical));
  SetUseContentsPreferredSize(true);
  SetContentsLayerType(ui::LAYER_NOT_DRAWN);
  auto list = std::make_unique<views::View>();
  list->SetUseDefaultFillLayout(false);
  list->GetViewAccessibility().SetRole(ax::mojom::Role::kListBox);
  list->GetViewAccessibility().SetName(l10n_util::GetStringUTF16(IDS_CROFFICE_NAV_PAGES));
  SetContents(std::move(list));
  scrolled_ = AddContentsScrolledCallback(base::BindRepeating(&WordPagePreviews::Schedule, base::Unretained(this)));
  RegisterPostLayoutCallback(base::BindRepeating(
      [](WordPagePreviews* self, views::ScrollView*) { self->Schedule(); }, base::Unretained(this)));
}
WordPagePreviews::~WordPagePreviews() = default;

void WordPagePreviews::Update(size_t count, size_t page) {
  if (count_ != count) {
    count_ = count;
    contents()->SetPreferredSize(gfx::Size(1, base::saturated_cast<int>(count * row_height_)));
  }
  if (page < count && selected_ != page) {
    selected_ = page;
    reveal_ = true;
  }
  Schedule();
}

void WordPagePreviews::InvalidatePages() {
  for (auto& [index, button] : rows_) button->dirty = true;
  Schedule();
}

void WordPagePreviews::ClearRows() {
  refresh_.Stop();
  rows_.clear();
  contents()->RemoveAllChildViews();
}

void WordPagePreviews::Reset() {
  count_ = 0;
  selected_.reset();
  reveal_ = false;
  ClearRows();
  contents()->SetPreferredSize(gfx::Size());
}

void WordPagePreviews::VisibilityChanged(views::View* starting_from, bool visible) {
  ScrollView::VisibilityChanged(starting_from, visible);
  if (!contents()) return;
  if (visible) {
    reveal_ = true;
    Schedule();
  } else {
    ClearRows();
  }
}

void WordPagePreviews::Schedule() {
  if (count_ && IsDrawn() && !refresh_.IsRunning())
    refresh_.Start(FROM_HERE, base::Milliseconds(1), this, &WordPagePreviews::Refresh);
}

void WordPagePreviews::Refresh() {
  auto visible = GetVisibleRect();
  if (!IsDrawn() || visible.IsEmpty() || !selected_) return;
  if (reveal_) {
    const int top = base::saturated_cast<int>(*selected_ * row_height_);
    if (contents()->height() < top + row_height_) return;
    reveal_ = false;
    contents()->ScrollRectToVisible(gfx::Rect(0, top, 1, row_height_));
    visible = GetVisibleRect();
  }
  const size_t first = std::max(0, visible.y()) / row_height_;
  const size_t end = std::min(count_, size_t((visible.bottom() - 1) / row_height_ + 1));
  const size_t begin = first ? first - 1 : 0;
  const size_t limit = std::min(count_, end + 1);
  for (auto it = rows_.begin(); it != rows_.end();) {
    if (it->first >= begin && it->first < limit) {
      ++it;
    } else {
      auto* button = it->second.get();
      it = rows_.erase(it);
      contents()->RemoveChildViewT(button);
    }
  }
  std::optional<size_t> next;
  int best = 0;
  size_t pending = 0;
  for (size_t i = begin; i < limit; ++i) {
    auto& button = rows_[i];
    if (!button) button = contents()->AddChildView(std::make_unique<PageButton>(i, base::BindRepeating(jump_, i)));
    button->SetBounds(0, base::saturated_cast<int>(i * row_height_), visible.width(), row_height_);
    button->Select(i == *selected_);
    button->Fit();
    if (button->dirty) {
      ++pending;
      const int priority = i >= first && i < end ? (i == *selected_ ? 3 : 2) : 1;
      if (priority > best) { best = priority; next = i; }
    }
  }
  if (next) rows_.at(*next)->SetPage(render_.Run(*next));
  if (pending > 1) Schedule();
}

bool WordPagePreviews::OnKeyPressed(const ui::KeyEvent& event) {
  if (!selected_ || !count_) return ScrollView::OnKeyPressed(event);
  size_t page = *selected_;
  switch (event.key_code()) {
    case ui::VKEY_UP: if (page) --page; break;
    case ui::VKEY_DOWN: page = std::min(page + 1, count_ - 1); break;
    case ui::VKEY_HOME: page = 0; break;
    case ui::VKEY_END: page = count_ - 1; break;
    default: return ScrollView::OnKeyPressed(event);
  }
  jump_.Run(page);
  return true;
}

BEGIN_METADATA(WordPagePreviews)
END_METADATA
}  // namespace croffice
