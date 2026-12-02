#include "crOffice/office_editor.h"
#include "crOffice/office_frame.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <map>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "base/auto_reset.h"
#include "base/callback_list.h"
#include "base/i18n/break_iterator.h"

#include "base/i18n/case_conversion.h"
#include "base/i18n/char_iterator.h"
#include "base/i18n/number_formatting.h"
#include "base/i18n/time_formatting.h"
#include "base/i18n/unicodestring.h"
#include "third_party/icu/source/i18n/unicode/numfmt.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/functional/callback_helpers.h"
#include "base/memory/raw_ptr.h"
#include "base/logging.h"
#include "base/time/time.h"
#include "base/memory/weak_ptr.h"
#include "base/numerics/clamped_math.h"
#include "base/numerics/safe_conversions.h"
#include "base/scoped_observation.h"
#include "base/timer/timer.h"
#include "base/memory/raw_ref.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/bind_post_task.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "chrome/app/vector_icons/vector_icons.h"
#include "components/vector_icons/vector_icons.h"
#include "crOffice/grit/croffice_strings.h"
#include "ui/views/controls/textfield/textfield.h"
#include "crOffice/office_document.h"
#include "crOffice/picture_loader.h"
#include "crOffice/qwen_command.h"
#include "crOffice/script/word_script.h"
#include "crOffice/office_settings.h"
#include "ui/views/controls/slider.h"
#include "ui/views/controls/button/image_button_factory.h"
#include "ui/views/controls/highlight_path_generator.h"
#include "ui/views/controls/button/label_button.h"
#include "ui/views/layout/flex_layout.h"
#include "ui/views/view_class_properties.h"
#include "ui/views/masked_targeter_delegate.h"
#include "ui/views/view_targeter.h"
#include "crOffice/word_layout.h"
#include "crOffice/writer_toolbar.h"
#include "crOffice/toolbar_controls.h"
#include "crOffice/sheet_toolbar.h"
#include "libcr/document_text_layout.h"
#include "libcr/document_text_weight.h"
#include "libcr/overlay_scroll_bar.h"
#include "libcr/svg_icon.h"
#include "ui/base/clipboard/clipboard.h"
#include "ui/base/clipboard/scoped_clipboard_writer.h"
#include "ui/base/cursor/cursor.h"
#include "ui/base/ime/text_edit_commands.h"
#include "ui/touch_selection/touch_editing_controller.h"
#include "ui/base/models/image_model.h"
#include "ui/base/models/dialog_model.h"
#include "ui/views/bubble/bubble_dialog_model_host.h"
#include "ui/base/models/table_model_observer.h"
#include "ui/base/resource/resource_bundle.h"
#include "ui/strings/grit/ui_strings.h"
#include "ui/strings/grit/ax_strings.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/color/color_id.h"
#include "ui/color/color_provider.h"
#include "ui/compositor/layer_type.h"
#include "ui/compositor/compositor.h"
#include "ui/compositor/compositor_animation_observer.h"
#include "ui/events/event.h"
#include "ui/events/gestures/physics_based_fling_curve.h"
#include "ui/gfx/scoped_canvas.h"
#include "ui/gfx/animation/animation.h"
#include "ui/gfx/animation/slide_animation.h"
#include "ui/gfx/color_utils.h"
#include "ui/gfx/canvas.h"
#include "cc/paint/color_filter.h"
#include "cc/paint/paint_flags.h"
#include "cc/paint/paint_filter.h"
#include "cc/paint/paint_image_builder.h"
#include "libcr/svg/svg_decoder.h"
#include "cc/paint/record_paint_canvas.h"
#include "third_party/icu/source/common/unicode/uchar.h"
#include "base/numerics/angle_conversions.h"
#include "cc/paint/paint_shader.h"
#include "cc/paint/paint_recorder.h"
#include "third_party/skia/include/core/SkTileMode.h"
#include "cc/paint/path_effect.h"
#include "third_party/skia/include/core/SkPathBuilder.h"
#include "ui/compositor/layer.h"
#include "ui/compositor/layer_animator.h"
#include "ui/compositor/scoped_layer_animation_settings.h"
#include "ui/gfx/geometry/outsets.h"
#include "ui/gfx/geometry/skia_conversions.h"
#include "ui/gfx/geometry/transform.h"
#include "ui/gfx/image/image_skia.h"
#include "ui/gfx/image/image_skia_rep.h"
#include "ui/gfx/render_text.h"
#include "ui/gfx/text_utils.h"
#include "ui/gfx/text_elider.h"
#include "ui/shell_dialogs/select_file_dialog.h"
#include "ui/shell_dialogs/select_file_policy.h"
#include "ui/shell_dialogs/selected_file_info.h"
#include "ui/accessibility/ax_action_data.h"
#include "ui/views/accessibility/ax_virtual_view.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/background.h"
#include "ui/views/border.h"
#include "ui/base/menu_source_utils.h"
#include "ui/base/mojom/menu_source_type.mojom.h"
#include "ui/menus/simple_menu_model.h"
#include "ui/views/controls/menu/menu_runner.h"
#include "ui/views/controls/button/menu_button.h"
#include "ui/views/controls/button/md_text_button.h"
#include "ui/views/controls/separator.h"
#include "ui/views/controls/image_view.h"
#include "ui/views/controls/label.h"
#include "ui/views/controls/table/table_view.h"
#include "ui/views/controls/table/table_view_observer.h"
#include "ui/views/context_menu_controller.h"
#include "ui/views/controls/resize_area.h"
#include "ui/views/controls/resize_area_delegate.h"
#include "ui/views/controls/scroll_view.h"
#include "ui/views/controls/textarea/textarea.h"
#include "ui/views/controls/textfield/textfield_controller.h"
#include "ui/views/focus/focus_manager.h"
#include "ui/views/layout/box_layout.h"
#include "ui/views/view_tracker.h"
#include "ui/views/view_utils.h"
#include "ui/views/widget/widget.h"

namespace croffice {
BEGIN_METADATA(OfficeEditor)
END_METADATA

namespace {

using Orientation = views::BoxLayout::Orientation;
using l10n_util::GetStringUTF16;

ui::ImageModel DocumentIcon(std::string_view format) {
  int resource_id = 0;
  if (format == "docx") resource_id = IDR_CROFFICE_WRITER_ICON;
  if (format == "xlsx") resource_id = IDR_CROFFICE_CALC_ICON;
  if (format == "pptx") resource_id = IDR_CROFFICE_SLIDE_ICON;
  if (resource_id) {
    libcr::SvgIconCache icon(
        ui::ResourceBundle::GetSharedInstance().LoadDataResourceString(resource_id),
        gfx::SizeF(64, 64));
    auto image = icon.GetImageModel(gfx::Size(64, 64));
    if (!image.IsEmpty()) return image;
  }
  return ui::ImageModel::FromVectorIcon(vector_icons::kDescriptionIcon, ui::kColorSysPrimary, 20);
}

sk_sp<cc::PaintShader> PatternShader(const WordShading& fill, SkColor foreground, SkColor background,
                                     const SkMatrix* placement = nullptr) {
  cc::PaintRecorder recorder;
  auto* tile = recorder.beginRecording();
  cc::PaintFlags ink;
  ink.setColor(background);
  tile->drawRect(SkRect::MakeWH(8, 8), ink);
  ink.setBlendMode(SkBlendMode::kSrc);
  ink.setColor(foreground);
  for (int y = 0; y < 8; ++y) {
    for (int x = 0; x < 8; ++x) {
      const bool horizontal = y < fill.coverage, vertical = x < fill.coverage;
      const bool down = ((x - y + 8) % 8) < fill.coverage, up = ((x + y) % 8) < fill.coverage;
      bool mark = false;
      switch (fill.pattern) {
        case WordShading::kClear: break;
        case WordShading::kPercent: {
          int rank = 0;
          for (int bit = 0; bit < 3; ++bit)
            rank = 4 * rank + 2 * (((x ^ y) >> bit) & 1) + ((y >> bit) & 1);
          mark = rank < (fill.coverage * 64 + 50) / 100;
          break;
        }
        case WordShading::kHorizontal: mark = horizontal; break;
        case WordShading::kVertical: mark = vertical; break;
        case WordShading::kDown: mark = down; break;
        case WordShading::kUp: mark = up; break;
        case WordShading::kCross: mark = horizontal || vertical; break;
        case WordShading::kDiagonalCross: mark = up || down; break;
      }
      if (mark) tile->drawRect(SkRect::MakeXYWH(x, y, 1, 1), ink);
    }
  }
  return cc::PaintShader::MakePaintRecord(recorder.finishRecordingAsPicture(), SkRect::MakeWH(8, 8),
                                         SkTileMode::kRepeat, SkTileMode::kRepeat, placement);
}

void PaintWordShading(gfx::Canvas& canvas, const gfx::Rect& bounds, const WordShading& fill) {
  if (fill.pattern == WordShading::kClear) {
    canvas.FillRect(bounds, SK_ColorBLACK | fill.background);
    return;
  }
  cc::PaintFlags paint;
  paint.setShader(PatternShader(fill, SK_ColorBLACK | fill.foreground, SK_ColorBLACK | fill.background));
  canvas.DrawRect(bounds, paint);
}

cc::PaintFlags ShadowLayer(const DrawingShadow& shadow, const gfx::Transform& transform,
                           cc::DropShadowPaintFilter::ShadowMode mode) {
  SkVector delta{shadow.x, shadow.y};
  SkMatrix inverse;
  if (!shadow.rotate && gfx::TransformToFlattenedSkMatrix(transform).invert(&inverse))
    delta = inverse.mapVector(delta);
  cc::PaintFlags layer;
  layer.setImageFilter(sk_make_sp<cc::DropShadowPaintFilter>(delta.x(), delta.y(), shadow.blur / 2,
      shadow.blur / 2, SkColor4f::FromColor(shadow.color), mode, nullptr));
  return layer;
}

cc::PaintFlags InnerShadowLayer(const DrawingShadow& shadow, bool foreground) {
  // Keep the part of the source alpha left uncovered by its displaced blurred copy.
  auto displaced = sk_make_sp<cc::DropShadowPaintFilter>(shadow.x, shadow.y, shadow.blur / 2,
      shadow.blur / 2, SkColors::kBlack, cc::DropShadowPaintFilter::ShadowMode::kDrawShadowOnly, nullptr);
  auto edge = sk_make_sp<cc::XfermodePaintFilter>(SkBlendMode::kSrcOut, std::move(displaced), nullptr);
  sk_sp<cc::PaintFilter> tint = sk_make_sp<cc::ColorFilterPaintFilter>(
      cc::ColorFilter::MakeBlend(SkColor4f::FromColor(shadow.color), SkBlendMode::kSrcIn), std::move(edge));
  if (foreground) tint = sk_make_sp<cc::XfermodePaintFilter>(SkBlendMode::kSrcOver, nullptr, std::move(tint));
  cc::PaintFlags layer;
  layer.setImageFilter(std::move(tint));
  return layer;
}

void PaintGlyphShadows(gfx::Canvas& canvas, gfx::RenderText& text, const Block& block, bool inner = false) {
  const auto effect = inner ? &Run::inner_shadow : &Run::shadow;
  size_t offset = 0;
  for (size_t i = 0; i < block.runs.size();) {
    const auto& shadow = block.runs[i].*effect;
    const size_t start = offset;
    do { offset += block.runs[i++].text.size(); } while (i < block.runs.size() && shadow == block.runs[i].*effect);
    if (!shadow || offset == start || offset > text.text().size()) continue;
    SkPathBuilder mask;
    for (auto box : text.GetSubstringBounds(gfx::Range(start, offset))) mask.addRect(gfx::RectToSkRect(box));
    canvas.sk_canvas()->saveLayer(inner ? InnerShadowLayer(*shadow, false) :
        ShadowLayer(*shadow, gfx::Transform(), cc::DropShadowPaintFilter::ShadowMode::kDrawShadowOnly));
    canvas.sk_canvas()->clipPath(mask.detach(), false);
    const bool focused = text.focused();
    text.set_focused(false);
    text.Draw(&canvas);
    text.set_focused(focused);
    canvas.Restore();
  }
}

void ShowWordComments(views::View* anchor, std::shared_ptr<const WordCommentThread> thread,
                      base::OnceClosure closed = {}) {
  ui::DialogModel::Builder dialog;
  if (closed) dialog.SetDialogDestroyingCallback(std::move(closed));
  dialog.SetAccessibleTitle(GetStringUTF16(IDS_AX_ROLE_COMMENT));
  for (const auto& comment : *thread) {
    std::u16string heading;
    if (comment.depth) heading = std::u16string(std::min<size_t>(comment.depth - 1, 8), u'\u2002') + u"↳ ";
    dialog.AddParagraph(ui::DialogModelLabel(comment.text), heading + comment.author);
  }
  auto bubble = std::make_unique<views::BubbleDialogModelHost>(
      dialog.Build(), anchor, views::BubbleBorder::TOP_LEFT);
  views::BubbleDialogDelegate::CreateBubbleDeprecated(
      std::move(bubble), views::Widget::InitParams::NATIVE_WIDGET_OWNS_WIDGET)->Show();
}

constexpr SkColor kWordFormShade = SK_ColorBLACK | Run::kFormShadeRGB;

class FormCheckboxBackground : public views::Background {
 public:
  FormCheckboxBackground(bool checked, SkColor color, bool shade) : checked_(checked), color_(color), shade_(shade) {}
  void Paint(gfx::Canvas* canvas, views::View* view) const override {
    if (shade_) canvas->FillRect(view->GetLocalBounds(), kWordFormShade);
    const int side = std::max(1, std::min(view->width(), view->height()) - 2);
    gfx::Rect box(1, 1, side, side);
    canvas->DrawRect(gfx::RectF(box), color_);
    if (checked_) {
      canvas->DrawLine(box.origin(), box.bottom_right() - gfx::Vector2d(1, 1), color_);
      canvas->DrawLine(gfx::Point(box.right() - 1, box.y()), gfx::Point(box.x(), box.bottom() - 1), color_);
    }
  }
 private:
  const bool checked_;
  const SkColor color_;
  const bool shade_;
};

class WordFormTextBackground : public views::Background {
 public:
  WordFormTextBackground(std::shared_ptr<const WordFormChoices> choices, size_t selected, SkColor color, bool shade)
      : choices_(std::move(choices)), selected_(selected), color_(color), shade_(shade) {}
  void Paint(gfx::Canvas* canvas, views::View* view) const override {
    auto bounds = view->GetLocalBounds();
    if (shade_) canvas->FillRect(bounds, kWordFormShade);
    if (choices_->dropdown) {
      const int arrow = std::min(bounds.width(), choices_->size);
      const int x = bounds.right() - arrow / 2;
      const int y = bounds.CenterPoint().y();
      const int half = std::max(1, arrow / 4);
      canvas->DrawLine(gfx::Point(x - half, y - half / 2), gfx::Point(x, y + half / 2), color_);
      canvas->DrawLine(gfx::Point(x, y + half / 2), gfx::Point(x + half, y - half / 2), color_);
      bounds.set_width(bounds.width() - arrow);
    }
    canvas->DrawStringRectWithFlags(choices_->labels[selected_], FormFont(*choices_, selected_),
        color_, bounds, gfx::Canvas::TEXT_ALIGN_CENTER | gfx::Canvas::NO_ELLIPSIS);
  }
 private:
  std::shared_ptr<const WordFormChoices> choices_;
  size_t selected_;
  SkColor color_;
  const bool shade_;
};

DEFINE_LOCAL_ELEMENT_IDENTIFIER_VALUE(kTableRows);
DEFINE_LOCAL_ELEMENT_IDENTIFIER_VALUE(kAiInstruction);
DEFINE_LOCAL_ELEMENT_IDENTIFIER_VALUE(kTableColumns);
DEFINE_LOCAL_ELEMENT_IDENTIFIER_VALUE(kDefaultChecked);
DEFINE_LOCAL_ELEMENT_IDENTIFIER_VALUE(kFieldEnabled);

class WordInputField : public views::Textfield, public views::TextfieldController {
 public:
  using Change = base::RepeatingCallback<void(const std::u16string&)>;
  WordInputField(const WordFormChoices& choices, Change change, base::RepeatingCallback<void(bool)> navigate,
                 base::RepeatingCallback<void(bool)> history)
      : choices_(choices), change_(std::move(change)), navigate_(std::move(navigate)), history_(std::move(history)) {
    SetController(this);
    SetFontList(FormFont(choices, 0));
    SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(0, 1)));
  }
  void ContentsChanged(views::Textfield*, const std::u16string& contents) override {
    const auto limit = choices_->TextLimit(contents);
    if (limit < contents.size()) {
      const auto text = contents.substr(0, limit);
      SetText(text);
      change_.Run(text);
    } else change_.Run(contents);
  }
  bool SkipDefaultKeyEventProcessing(const ui::KeyEvent& event) override {
    return event.key_code() == ui::VKEY_TAB || Textfield::SkipDefaultKeyEventProcessing(event);
  }
  bool HandleKeyEvent(views::Textfield*, const ui::KeyEvent& event) override {
    if (event.type() != ui::EventType::kKeyPressed || GetReadOnly()) return false;
    if (event.key_code() == ui::VKEY_TAB && !event.IsControlDown() && !event.IsAltDown()) {
      navigate_.Run(event.IsShiftDown());
      return true;
    }
    if (event.IsControlDown() && !event.IsAltDown() && (event.key_code() == ui::VKEY_Z || event.key_code() == ui::VKEY_Y)) {
      history_.Run(event.key_code() == ui::VKEY_Y || event.IsShiftDown());
      return true;
    }
    return false;
  }
 private:
  const raw_ref<const WordFormChoices> choices_;
  Change change_;
  base::RepeatingCallback<void(bool)> navigate_, history_;
};

class WordCheckboxButton : public views::Button, public ui::SimpleMenuModel::Delegate {
  METADATA_HEADER(WordCheckboxButton, views::Button)
 public:
  using Navigate = base::RepeatingCallback<void(bool)>;
  WordCheckboxButton(size_t id, bool filling, bool shade, PressedCallback activate, Navigate navigate,
                     base::RepeatingCallback<void(size_t)> select, SkColor color)
      : Button(std::move(activate)), filling_(filling), shade_(shade), navigate_(std::move(navigate)), select_(std::move(select)), color_(color) {
    SetID(ViewId(id));
    SetFocusBehavior(FocusBehavior::ALWAYS);
    SetRequestFocusOnPress(true);
    GetViewAccessibility().SetRole(ax::mojom::Role::kCheckBox);
  }
  static int ViewId(size_t id) { return -10000 - static_cast<int>(id); }
  void Refresh(const WordCheckbox& field) {
    const bool checked = field.current.value();
    choices_ = field.choices;
    if (choices_ && choices_->dropdown) {
      selected_ = field.current.selection;
      GetViewAccessibility().SetRole(ax::mojom::Role::kComboBoxSelect);
      GetViewAccessibility().SetHasPopup(ax::mojom::HasPopup::kMenu);
      GetViewAccessibility().SetValue(choices_->labels[selected_]);
    } else GetViewAccessibility().SetCheckedState(checked ? ax::mojom::CheckedState::kTrue : ax::mojom::CheckedState::kFalse);
    SetEnabled(choices_ ? field.current.enabled && (!choices_->dropdown || (filling_ && field.fillable)) :
               !filling_ || (field.fillable && field.current.enabled));
    if (choices_) SetBackground(std::make_unique<WordFormTextBackground>(choices_,
        choices_->dropdown ? selected_ : checked, color_, shade_));
    else SetBackground(std::make_unique<FormCheckboxBackground>(checked, color_, shade_));
    SchedulePaint();
  }
  bool OnMousePressed(const ui::MouseEvent& event) override {
    double_click_ = event.GetClickCount() == 2;
    return Button::OnMousePressed(event);
  }
  void NotifyClick(const ui::Event& event) override {
    if (choices_ && choices_->dropdown) {
      if (runner_ && runner_->IsRunning()) return;
      runner_.reset();
      menu_ = std::make_unique<ui::SimpleMenuModel>(this);
      for (size_t i = 0; i < choices_->labels.size(); ++i)
        menu_->AddCheckItem(static_cast<int>(i + 1), choices_->labels[i]);
      runner_ = std::make_unique<views::MenuRunner>(menu_.get(), views::MenuRunner::COMBOBOX);
      runner_->RunMenuAt(GetWidget(), nullptr, GetBoundsInScreen(), views::MenuAnchorPosition::kTopLeft,
                         ui::GetMenuSourceTypeForEvent(event));
    } else if (choices_ || filling_ || !event.IsMouseEvent() || double_click_) Button::NotifyClick(event);
  }
  bool SkipDefaultKeyEventProcessing(const ui::KeyEvent& event) override {
    return IsFormTab(event) || Button::SkipDefaultKeyEventProcessing(event);
  }
  bool OnKeyPressed(const ui::KeyEvent& event) override {
    if (choices_ && choices_->dropdown && event.key_code() == ui::VKEY_DOWN) {
      NotifyClick(event);
      return true;
    }
    if (!IsFormTab(event)) return Button::OnKeyPressed(event);
    navigate_.Run(event.IsShiftDown());
    return true;
  }
 private:
  bool IsFormTab(const ui::KeyEvent& event) const {
    return filling_ && event.key_code() == ui::VKEY_TAB && !event.IsControlDown() && !event.IsAltDown();
  }
  bool IsCommandIdChecked(int command) const override { return selected_ == static_cast<size_t>(command - 1); }
  void ExecuteCommand(int command, int) override { select_.Run(static_cast<size_t>(command - 1)); }
  std::shared_ptr<const WordFormChoices> choices_;
  size_t selected_ = 0;
  std::unique_ptr<ui::SimpleMenuModel> menu_;
  std::unique_ptr<views::MenuRunner> runner_;
  bool double_click_ = false;
  const bool filling_, shade_;
  Navigate navigate_;
  base::RepeatingCallback<void(size_t)> select_;
  const SkColor color_;
};

BEGIN_METADATA(WordCheckboxButton)
END_METADATA

class MatrixBackground : public views::Background {
 public:
  explicit MatrixBackground(std::shared_ptr<const WordMatrix> matrix) : matrix_(std::move(matrix)) {}
  void Paint(gfx::Canvas* canvas, views::View* view) const override {
    LayoutWordMatrix(*matrix_, canvas, view->size());
  }
 private:
  std::shared_ptr<const WordMatrix> matrix_;
};

class WordShadingBackground : public views::Background {
 public:
  explicit WordShadingBackground(WordShading fill) : fill_(fill) {}
  void Paint(gfx::Canvas* canvas, views::View* view) const override {
    PaintWordShading(*canvas, view->GetLocalBounds(), fill_);
  }
 private:
  WordShading fill_;
};

SkColor PaperColor(const Block& block) {
  return SK_ColorBLACK | block.ParagraphPaper();
}

int MeasureBlock(const Block& block, int width, gfx::Insets insets, bool word,
                 std::u16string_view displayed_text, bool style_runs) {
  auto render = gfx::RenderText::CreateRenderText();
  render->SetFontList(BlockFont(block));
  render->SetMultiline(true);
  render->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
  render->SetDisplayRect(gfx::Rect(0, 0, std::max(16, width - insets.width()), 100000));
  render->SetText(displayed_text);
  if (style_runs) StyleRuns(render.get(), block, block.runs);
  int line_height = std::max(1, render->GetStringSize().height());
  return word || block.mark.drawing_text ? line_height + insets.height() : std::max(28, line_height + 10);
}

gfx::Insets SlideParagraphSpacing(const Block& block, int width, bool first, bool last) {
  auto before = first && !block.slide_edge_spacing ? Block::SlideSpacing{} : block.slide_before;
  auto after = last && !block.slide_edge_spacing ? Block::SlideSpacing{} : block.slide_after;
  if ((before.percent && before.value) || (after.percent && after.value)) {
    auto render = gfx::RenderText::CreateRenderText();
    render->SetCursorEnabled(false);
    render->SetFontList(BlockFont(block));
    render->SetMultiline(true);
    render->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
    render->SetDisplayRect(gfx::Rect(0, 0, std::max(1, width), 100000));
    render->SetText(block.Text());
    StyleRuns(render.get(), block, block.runs);
    render->SetMinLineHeight(0);
    render->SetLineSpacing(1, 0);
    const auto height = [&](size_t position, gfx::LogicalCursorDirection affinity) {
      return render->text().empty() ? render->font_list().GetHeight() :
             render->GetLineSizeF(gfx::SelectionModel(position, affinity)).height();
    };
    if (before.percent) before.value *= height(0, gfx::CURSOR_FORWARD);
    if (after.percent) after.value *= height(render->text().size(), gfx::CURSOR_BACKWARD);
  }
  return gfx::Insets::TLBR(base::ClampRound(before.value), 0, base::ClampRound(after.value), 0);
}

base::span<const Block> SlideBodyAt(const OfficeDocument& doc, size_t index) {
  const auto body = doc.blocks[index].slide_body;
  size_t first = index, end = index + 1;
  while (first && doc.blocks[first - 1].slide_body == body) --first;
  while (end < doc.blocks.size() && doc.blocks[end].slide_body == body) ++end;
  return base::span(doc.blocks).subspan(first, end - first);
}

Block SlideMarker(const Block& block) {
  Block marker;
  const auto& text = block.TypingAt(0);
  auto& run = marker.runs.emplace_back(block.list_marker);
  run.rgb = block.slide_bullet_color ? block.slide_bullet_color : text.rgb;
  run.size = block.slide_bullet_pixels ? block.slide_bullet_pixels : text.size;
  marker.slide_font_scale = block.slide_font_scale * (block.slide_bullet_pixels ? 1 : block.slide_bullet_scale);
  return marker;
}

bool HasSlideMarker(const Block& block) {
  return block.slide_bullet_image.has_value() || !block.list_marker.text.empty();
}

gfx::Size SlideMarkerSize(const Block& block) {
  const auto font = BlockFont(SlideMarker(block));
  if (!block.slide_bullet_image) return {gfx::GetStringWidth(block.list_marker.text, font), font.GetHeight()};
  const auto source = block.slide_bullet_image->size;
  const int height = font.GetFontSize();
  const int width = base::ClampRound(double(height) * source.width() / std::max(1, source.height()));
  return {std::clamp(width, 1, 100000), height};
}

void UpdateSlideMarker(views::Label* label, const Block& block) {
  const auto marker = SlideMarker(block);
  const auto color = marker.runs.front().rgb;
  if (color) label->SetEnabledColor(SK_ColorBLACK | *color);
  else label->SetEnabledColor(ui::kColorLabelForeground);
  label->SetFontList(BlockFont(marker));
  const bool rtl = block.slide_rtl.value_or(false);
  label->SetHorizontalAlignment(rtl ? gfx::ALIGN_RIGHT : gfx::ALIGN_LEFT);
  label->SetVerticalAlignment(gfx::ALIGN_TOP);
  label->SetPreferredSize(std::nullopt);
  auto size = label->GetPreferredSize();
  const int leading = rtl ? block.right_indent : block.left_indent;
  size.set_width(std::max(size.width(), leading - std::max(0, leading + block.first_indent)));
  label->SetPreferredSize(size);
}

gfx::Size FittedSlideSize(base::span<const Block> paragraphs) {
  const auto& first = paragraphs.front();
  const auto insets = first.slide_insets;
  const int original_width = first.bounds.width();
  int width = first.wrap_text_in_shape ? original_width : 1;
  int height = insets.height();
  bool edited = false;
  size_t previous = SIZE_MAX;
  for (const auto& block : paragraphs) {
    edited |= block.runs != block.original || previous == block.source_index;
    previous = block.source_index;
    const bool rtl = block.slide_rtl.value_or(false);
    const int leading = rtl ? block.right_indent : block.left_indent;
    const int trailing = rtl ? block.left_indent : block.right_indent;
    int indent = leading;
    if (HasSlideMarker(block))
      indent = std::max(indent, std::max(0, indent + block.first_indent) + SlideMarkerSize(block).width());
    indent += trailing;
    const int available = std::max(16, original_width - insets.width() - indent);
    auto text = gfx::RenderText::CreateRenderText();
    text->SetFontList(BlockFont(block));
    text->SetMultiline(true);
    text->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
    text->SetDisplayRect(gfx::Rect(available, 100000));
    text->SetText(block.Text());
    StyleRuns(text.get(), block, block.runs);
    const auto size = text->GetStringSize();
    auto spacing = SlideParagraphSpacing(block, available, &block == &first, &block == &paragraphs.back());
    const int bullet_height = block.slide_bullet_image ? SlideMarkerSize(block).height() : 1;
    height = std::min(100000, height + std::max(bullet_height, size.height()) + spacing.height());
    if (!first.wrap_text_in_shape) width = std::max(width, size.width() + indent + insets.width());
  }
  gfx::Size size(std::clamp(width, 1, 100000), std::clamp(height, 1, 100000));
  if (!edited) size.SetToMax(first.bounds.size());
  return size;
}

std::vector<libcr::TextHighlight> RunHighlights(base::span<const Run> runs) {
  std::vector<libcr::TextHighlight> result;
  size_t offset = 0;
  for (const auto& run : runs) {
    const size_t end = offset + run.text.size();
    if ((run.highlight || run.form_shading) && end > offset)
      result.push_back({gfx::Range(offset, end), SK_ColorBLACK | run.highlight.value_or(kWordFormShade)});
    offset = end;
  }
  return result;
}

struct TextLines {
  struct Pattern { gfx::Range range; SkColor color; Run::LinePattern style; bool heavy; };
  std::vector<libcr::DoubleTextLine> double_lines;
  std::vector<Pattern> patterns;
};

TextLines CollectTextLines(base::span<const Run> runs, SkColor fallback) {
  TextLines result;
  size_t start = 0;
  for (const auto& run : runs) {
    const size_t end = start + run.text.size();
    if (run.underline == Run::Underline::kDouble && start < end)
      result.double_lines.push_back({gfx::Range(start, end), run.rgb ? SK_ColorBLACK | *run.rgb : fallback});
    if (run.double_strike && start < end)
      result.double_lines.push_back({gfx::Range(start, end), run.rgb ? SK_ColorBLACK | *run.rgb : fallback, true});
    if (run.underline == Run::Underline::kSingle && run.slide_underline != Run::LinePattern::kSolid && start < end)
      result.patterns.push_back({gfx::Range(start, end), run.rgb ? SK_ColorBLACK | *run.rgb : fallback, run.slide_underline, run.heavy_underline});
    start = end;
  }
  return result;
}

void PaintTextLines(gfx::Canvas& canvas, gfx::RenderText& text, const TextLines& lines, size_t offset = 0) {
  libcr::PaintDoubleTextLines(canvas, text, lines.double_lines, offset);
  if (lines.patterns.empty()) return;
  canvas.Save();
  if (text.clip_to_display_rect()) canvas.ClipRect(text.display_rect());
  for (const auto& line : lines.patterns) {
    const auto span = line.range.Intersect(gfx::Range(offset, offset + text.text().size()));
    if (!span.IsValid() || span.is_empty()) continue;
    for (const auto& box : text.GetSubstringBounds(gfx::Range(span.start() - offset, span.end() - offset))) {
      using Pattern = Run::LinePattern;
      const int unit = std::max(1, box.height() / 16);
      const int weight = line.heavy ? 2 * unit : unit;
      const int bottom = box.bottom() - weight;
      if (line.style == Pattern::kWavy || line.style == Pattern::kDoubleWave) {
        const int waves = line.style == Pattern::kDoubleWave ? 2 : 1;
        for (int wave = 0; wave < waves; ++wave) {
          const int baseline = bottom - wave * 3 * unit;
          for (int x = box.x(), y = baseline; x < box.right(); x += 2 * unit) {
            int next = y == baseline ? baseline - 2 * unit : baseline;
            int dx = std::min(2 * unit, box.right() - x);
            for (int stroke = 0; stroke < weight; ++stroke)
              canvas.DrawLine(gfx::Point(x, y + stroke), gfx::Point(x + dx, y + stroke + (next - y) * dx / (2 * unit)), line.color);
            y = next;
          }
        }
      } else {
        const int cycle = line.style == Pattern::kDotDotDash ? 3 : line.style == Pattern::kDotDash ? 2 : 1;
        for (int x = box.x(), segment = 0; x < box.right(); ++segment) {
          int ink = line.style == Pattern::kHeavy ? box.width() :
                    line.style == Pattern::kLongDash ? 8 * unit :
                    line.style == Pattern::kDotted || segment % cycle ? unit : 4 * unit;
          canvas.FillRect({x, bottom, std::min(ink, box.right() - x), weight}, line.color);
          x += ink + 2 * unit;
        }
      }
    }
  }
  canvas.Restore();
}

void PaintDataBar(gfx::Canvas& canvas, gfx::Rect box, const std::optional<CellDataBar>& bar) {
  if (!bar || box.IsEmpty()) return;
  const int width = base::ClampRound(box.width() * bar->fraction);
  if (bar->rtl) box.set_x(box.right() - width);
  box.set_width(width);
  if (box.IsEmpty()) return;
  cc::PaintFlags flags;
  SkPoint points[] = {SkPoint::Make(box.x(), 0), SkPoint::Make(box.right(), 0)};
  if (bar->rtl) std::swap(points[0], points[1]);
  SkColor4f colors[] = {SkColor4f::FromColor(SK_ColorBLACK | bar->color), SkColor4f::FromColor(0x30000000u | bar->color)};
  flags.setShader(cc::PaintShader::MakeLinearGradient(points, colors, nullptr, 2, SkTileMode::kClamp));
  canvas.DrawRect(box, flags);
}

void PaintCellIcon(gfx::Canvas& canvas, gfx::Rect box, const CellIcon& icon) {
  const int side = std::min({14, box.height(), box.width()});
  if (side <= 0) return;
  gfx::ScopedCanvas scoped(&canvas);
  canvas.Translate(gfx::Vector2d(icon.rtl ? box.right() - side : box.x(), box.CenterPoint().y() - side / 2));
  canvas.Scale(side / 16.f, side / 16.f);
  cc::PaintFlags flags;
  flags.setAntiAlias(true);
  constexpr SkColor colors[] = {0xffc52f32, 0xffc88d00, 0xff27833b};
  flags.setColor(icon.family == CellIcon::kQuarters ? SK_ColorBLACK : base::span(colors)[icon.level]);
  SkPathBuilder path;
  auto circle = SkRect::MakeXYWH(2, 2, 12, 12);
  if (icon.family == CellIcon::kLights) path.addOval(circle);
  else if (icon.family == CellIcon::kQuarters) {
    cc::PaintFlags border = flags;
    border.setStyle(cc::PaintFlags::kStroke_Style);
    canvas.sk_canvas()->drawOval(circle, border);
    if (!icon.level) return;
    if (icon.level == 4) path.addOval(circle);
    else { path.moveTo(8, 8); path.arcTo(circle, -90, 90 * icon.level, false); path.close(); }
  } else if (icon.family == CellIcon::kArrows) {
    path.moveTo(8, 1); path.lineTo(15, 8); path.lineTo(11, 8); path.lineTo(11, 15);
    path.lineTo(5, 15); path.lineTo(5, 8); path.lineTo(1, 8); path.close();
    path.transform(SkMatrix::RotateDeg(90.f * (2 - icon.level), {8, 8}));
  } else {
    flags.setStyle(cc::PaintFlags::kStroke_Style);
    flags.setStrokeWidth(2.6f);
    if (icon.level == 2) { path.moveTo(2, 8); path.lineTo(6, 12); path.lineTo(14, 3); }
    else if (icon.level == 1) { path.moveTo(8, 2); path.lineTo(8, 10); path.moveTo(8, 12); path.lineTo(8, 14); }
    else { path.moveTo(3, 3); path.lineTo(13, 13); path.moveTo(13, 3); path.lineTo(3, 13); }
  }
  canvas.sk_canvas()->drawPath(path.detach(), flags);
}

struct HyphenStyle {
  size_t end;
  gfx::FontList font;
  SkColor color;
};

std::vector<HyphenStyle> HyphenStyles(const Block& block, base::span<const Run> runs, const gfx::FontList& font, SkColor color) {
  std::vector<HyphenStyle> result;
  size_t end = 0;
  for (const auto& run : runs) {
    end += run.text.size();
    if ((!block.auto_hyphenation || block.suppress_hyphens) && !run.text.contains(u'\u00ad')) continue;
    const auto& family = WordFontFamily(run, 0xad);
    const bool complex = run.UsesComplexStyle(0xad);
    const auto weight = (complex ? run.complex_bold : run.bold) ? gfx::Font::Weight::BOLD : gfx::Font::Weight::NORMAL;
    const int style = (complex ? run.complex_italic : run.italic) ? gfx::Font::ITALIC : gfx::Font::NORMAL;
    int size = run.size ? run.size : font.GetFontSize();
    if (complex && run.complex_half_points) size = std::clamp((run.complex_half_points * 2 + 1) / 3, 1, 512);
    result.push_back({end, family.empty() ? font.Derive(size - font.GetFontSize(), style, weight) :
        gfx::FontList({family}, style, size, weight), run.rgb ? SK_ColorBLACK | *run.rgb : color});
  }
  return result;
}

// HarfBuzz hides U+00AD in the shaped text. Paint its discretionary glyph
// only when the Unicode line breaker actually took this break.
void PaintSoftHyphens(gfx::RenderText* render, gfx::Canvas* canvas,
                      base::span<const HyphenStyle> styles, size_t offset = 0) {
  const auto& text = render->text();
  if (styles.empty()) return;
  const size_t lines = render->GetNumLines();
  for (size_t line = 1; line <= lines; ++line) {
    const size_t end = render->GetTextIndexOfLine(line);
    if (!end || end > text.size() || ((end == text.size() || text[end - 1] != u'\u00ad') && !render->LineEndsWithHyphen(line - 1))) continue;
    auto style = std::ranges::lower_bound(styles, offset + end, {}, &HyphenStyle::end);
    if (style == styles.end()) continue;
    const auto& font = style->font;
    auto bounds = render->GetCursorBounds(gfx::SelectionModel(end, gfx::CURSOR_BACKWARD), true);
    const int width = gfx::GetStringWidth(u"-", font);
    const auto previous = render->IndexOfAdjacentGrapheme(end - 1, gfx::CURSOR_BACKWARD);
    const bool rtl = previous < end - 1 && render->GetCursorSpan(gfx::Range(previous, end - 1)).is_reversed();
    if (rtl) bounds.Offset(-width, 0);
    bounds.set_width(width);
    const auto color = render->focused() && render->selection().Contains(gfx::Range(end - 1, end)) ?
        render->selection_color() : style->color;
    canvas->DrawStringRectWithFlags(u"-", font, color, bounds, gfx::Canvas::NO_ELLIPSIS);
  }
}

// The host rotates the line and its input coordinates together. Counter-rotate
// upright graphemes only. Reuse shaped pixels for the whole cluster, including
// variation selectors, fallback faces and composition or selection styling.
gfx::Transform SlideTextTransform(const OfficeDocument& doc, const Block& block, gfx::Size size) {
  auto transform = doc.slide_transforms.at(block.shape);
  auto shift = doc.SlideResizeShift(block, size);
  transform.PostTranslate(shift.x(), shift.y());
  const gfx::PointF center(size.width() * .5f, size.height() * .5f);
  if (block.slide_upright) {
    const auto point = transform.MapPoint(center);
    gfx::Transform upright;
    upright.Translate(point.x() - center.x(), point.y() - center.y());
    return upright;
  }
  if (block.slide_text_rotation) {
    transform.Translate(center.x(), center.y());
    transform.Rotate(block.slide_text_rotation);
    transform.Translate(-center.x(), -center.y());
  }
  return transform;
}

void PaintEastAsianText(gfx::Canvas* canvas, gfx::RenderText& render, gfx::Size size,
                        base::FunctionRef<void(gfx::Canvas*)> paint) {
  gfx::Rect clip;
  if (!canvas->GetClipBounds(&clip)) return;
  clip.Intersect(gfx::Rect(size));
  std::map<std::pair<int, int>, std::vector<gfx::Rect>> tiles;
  SkPathBuilder cutouts;
  if (clip.IsEmpty()) return;
  const size_t lines = render.GetNumLines();
  if (!lines) { paint(canvas); return; }
  const auto visible_line = [&](int y) {
    return render.GetLineContainingCaret(render.FindCursorPosition({clip.x(), y}));
  };
  const size_t first = render.GetTextIndexOfLine(visible_line(clip.y()));
  const size_t after = visible_line(clip.bottom() - 1) + 1;
  const size_t end = after < lines ? render.GetTextIndexOfLine(after) : render.text().size();
  base::i18n::BreakIterator chars(std::u16string_view(render.text()).substr(first, end - first),
                                  base::i18n::BreakIterator::BREAK_CHARACTER);
  if (chars.Init()) {
    while (chars.Advance()) {
      const auto code = base::i18n::UTF16CharIterator(chars.GetString()).get();
      const int orientation = u_getIntPropertyValue(code, UCHAR_VERTICAL_ORIENTATION);
      if (orientation != U_VO_UPRIGHT && orientation != U_VO_TRANSFORMED_UPRIGHT) continue;
      const auto rect = render.GetCursorBounds(gfx::SelectionModel(first + chars.prev(), gfx::CURSOR_FORWARD), false);
      if (!rect.Intersects(clip)) continue;
      cutouts.addRect(gfx::RectToSkRect(rect));
      tiles[{rect.x() / 256, rect.y() / 256}].push_back(rect);
    }
  }
  if (tiles.empty()) { paint(canvas); return; }
  cc::InspectableRecordPaintCanvas recorder(size);
  gfx::Canvas recorded(&recorder, canvas->image_scale());
  paint(&recorded);
  auto record = recorder.ReleaseAsRecord();
  auto* sk = canvas->sk_canvas();
  sk->save();
  sk->clipPath(cutouts.detach(), SkClipOp::kDifference);
  sk->drawPicture(record);
  sk->restore();
  // Rasterize each visible group once, even for a long paragraph. Draw
  // individual clusters from that atlas without reshaping the text per glyph.
  for (const auto& [tile, cells] : tiles) {
    gfx::Rect bounds;
    for (const auto& rect : cells) bounds.Union(rect);
    const float scale = canvas->image_scale();
    gfx::ImageSkia image;
    if (bounds.width() * scale <= 2048 && bounds.height() * scale <= 2048) {
      gfx::Canvas atlas(bounds.size(), scale, false);
      atlas.Translate(-bounds.origin().OffsetFromOrigin());
      atlas.sk_canvas()->drawPicture(record);
      image = gfx::ImageSkia(gfx::ImageSkiaRep(atlas.GetBitmap(), scale));
    }
    for (const auto& rect : cells) {
      const auto center = gfx::RectF(rect).CenterPoint();
      sk->save();
      sk->clipRect(gfx::RectToSkRect(rect));
      sk->translate(center.x(), center.y());
      sk->rotate(-90);
      sk->translate(-center.x(), -center.y());
      if (image.isNull()) {
        sk->clipRect(gfx::RectToSkRect(rect));
        sk->drawPicture(record);
      } else {
        canvas->DrawImageInt(image, rect.x() - bounds.x(), rect.y() - bounds.y(), rect.width(), rect.height(),
                             rect.x(), rect.y(), rect.width(), rect.height(), true);
      }
      sk->restore();
    }
  }
}

struct TypingStyle {
  std::optional<Cursor> cursor;
  CharacterFormat format;
  const CharacterFormat* At(size_t block, gfx::Range selection) const {
    return cursor && cursor->block == block && cursor->selection == selection ? &format : nullptr;
  }
};

bool HasBookmark(const OfficeDocument& doc, const Block& block, int index) {
  if (index < 0 || static_cast<size_t>(index) >= block.link_targets.size()) return false;
  const auto& name = block.link_targets[index];
  if (name.starts_with(kExternalLink)) return true;
  if (doc.format == "pptx") return doc.slide_by_part.contains(name) || name.starts_with("ppaction://hlinkshowjump?jump=");
  return name.empty() || doc.bookmarks.contains(name);
}

bool TextRangeContains(gfx::RenderText* text, gfx::Range range, gfx::Point point) {
  if (!text->display_rect().Contains(point)) return false;
  return std::ranges::any_of(text->GetSubstringBounds(range),
      [&](const gfx::Rect& rect) { return rect.Contains(point); });
}

bool IsLinkPress(const ui::MouseEvent& event) {
  return event.IsOnlyLeftMouseButton() && event.GetClickCount() == 1 &&
         !event.IsShiftDown() && !event.IsAltDown();
}

gfx::FontList SheetFont(const OfficeDocument& doc, const Block& block) {
  const auto& style = doc.cell_styles[block.cell_style];
  return gfx::FontList({style.font_name.empty() ? doc.normal_font : style.font_name}, gfx::Font::NORMAL,
                       style.font_size ? style.font_size : base::ClampRound(doc.normal_font_points * 4 / 3),
                       gfx::Font::Weight::NORMAL);
}

std::u16string GridFormula(const OfficeDocument& doc, const Block& cell) {
  if (!doc.worksheet_styles[cell.section].show_formulas) return {};
  return doc.FormulaTooltip(cell);
}

void AlignSheetText(const OfficeDocument& doc, const Block& block, gfx::RenderText& render, bool editing, const Calculation& result, bool show_formula) {
  const auto& style = doc.cell_styles[block.cell_style];
  const auto table = doc.worksheet_styles[block.section].TableStyleAt({block.row, block.column});
  const auto& horizontal = style.horizontal.empty() ? table.horizontal : style.horizontal;
  const auto& vertical = style.vertical.empty() ? table.vertical : style.vertical;
  auto alignment = gfx::ALIGN_LEFT;
  if (horizontal == "center") alignment = gfx::ALIGN_CENTER;
  else if (horizontal == "right") alignment = gfx::ALIGN_RIGHT;
  else if (horizontal.empty() || horizontal == "general") {
    const bool formula = block.HasStoredFormula();
    if (result && !editing) {
      if (result->Number()) alignment = gfx::ALIGN_RIGHT;
      else if (!std::holds_alternative<std::u16string>(result->value)) alignment = gfx::ALIGN_CENTER;
    } else if (block.IsBooleanValue() || block.sheet_value == SheetValue::kError ||
        (formula && block.formula_cache && !block.numeric_cache && !block.date_cache && !block.string_cache))
      alignment = gfx::ALIGN_CENTER;
    else if (doc.CellNumber(block) ||
             (doc.EnteredFormula(block) && !editing)) alignment = gfx::ALIGN_RIGHT;
  }
  if (show_formula) alignment = gfx::ALIGN_LEFT;
  render.SetHorizontalAlignment(alignment);
  render.SetVerticalAlignment(vertical == "top" ? gfx::ALIGN_TOP :
      vertical == "center" ? gfx::ALIGN_MIDDLE : gfx::ALIGN_BOTTOM);
  render.SetMultiline((style.explicit_wrap ? style.wrap_text : table.wrap.value_or(style.wrap_text)) || render.text().find(u'\n') != std::u16string_view::npos);
}

SkColor StyleSheetText(const OfficeDocument& doc, const Block& block, gfx::RenderText& render,
                      const DifferentialStyle& style, std::optional<uint32_t> color) {
  const auto& base_style = doc.cell_styles[block.cell_style].appearance;
  const auto table = doc.worksheet_styles[block.section].TableStyleAt({block.row, block.column});
  const auto fill = style.fill ? style.fill : base_style.fill ? base_style.fill : table.fill;
  const SkColor background = fill ? SK_ColorBLACK | *fill : SK_ColorWHITE;

  if (style.foreground) color = style.foreground;
  else if (!color) color = table.foreground && !doc.cell_styles[block.cell_style].explicit_font_color ?
                           table.foreground : base_style.foreground;
  render.SetColor(color ? SK_ColorBLACK | *color :
                            color_utils::GetColorWithMaxContrast(background));
  render.SetWeight(style.bold.value_or(base_style.bold.value_or(table.bold.value_or(false))) ? gfx::Font::Weight::BOLD : gfx::Font::Weight::NORMAL);
  render.SetStyle(gfx::TEXT_STYLE_ITALIC, style.italic.value_or(base_style.italic.value_or(table.italic.value_or(false))));
  const auto& xf = doc.cell_styles[block.cell_style];
  render.SetStyle(gfx::TEXT_STYLE_STRIKE, xf.explicit_strike ? xf.strike : table.strike.value_or(xf.strike));
  render.SetStyle(gfx::TEXT_STYLE_UNDERLINE, xf.explicit_underline ? xf.underline : table.underline.value_or(xf.underline));
  if (!render.text().empty()) {
    gfx::Range all(0, render.text().size());
    render.ApplyFontFamily(xf.explicit_family ? "" : table.font_family, all);
    render.ApplyFontSizeOverride(xf.explicit_size ? 0 : table.font_size, all);
  }
  if (block.sheet_value == SheetValue::kText && render.text() == block.Text()) {
    size_t offset = 0;
    for (const auto& run : block.runs) {
      gfx::Range range(offset, offset + run.text.size());
      offset = range.end();
      if (range.is_empty()) continue;
      if (run.rgb && !style.foreground) render.ApplyColor(SK_ColorBLACK | *run.rgb, range);
      if (run.sheet_bold && !style.bold) render.ApplyWeight(*run.sheet_bold ? gfx::Font::Weight::BOLD : gfx::Font::Weight::NORMAL, range);
      if (run.sheet_italic && !style.italic) render.ApplyStyle(gfx::TEXT_STYLE_ITALIC, *run.sheet_italic, range);
      if (run.sheet_underline) render.ApplyStyle(gfx::TEXT_STYLE_UNDERLINE, *run.sheet_underline, range);
      if (run.sheet_strike) render.ApplyStyle(gfx::TEXT_STYLE_STRIKE, *run.sheet_strike, range);
      if (!run.family.empty()) render.ApplyFontFamily(run.family, range);
      if (run.size) render.ApplyFontSizeOverride(run.size, range);
    }
  }
  return background;
}

void PaintTabLeaders(gfx::Canvas& canvas, gfx::RenderText& text, const TabLeaders& leaders, SkColor color) {
  for (const auto& [offset, leader] : leaders) {
    if (offset >= text.text().size() || text.text()[offset] != u'\t') continue;
    for (const auto& rect : text.GetSubstringBounds(gfx::Range(offset, offset + 1)))
      DrawWordTabLeader(canvas, leader, rect.x(), rect.right(), rect.y() + text.font_list().GetBaseline(),
                        text.font_list().GetFontSize(), color);
  }
}

class ParagraphField : public views::Textarea {
  METADATA_HEADER(ParagraphField, views::Textarea)
 public:
  ParagraphField(size_t index, const OfficeDocument& doc, views::TextfieldController* controller,
                 base::RepeatingCallback<void(bool)> history,
                 base::RepeatingCallback<void(const std::string&)> follow_bookmark,
                 gfx::Insets insets, bool word, const TypingStyle& typing, base::RepeatingClosure focused)
      : index(index), document_(doc), block_(doc.blocks[index]), word_(word), typing_(typing), history_(std::move(history)),
        follow_bookmark_(std::move(follow_bookmark)), focused_(std::move(focused)) {
    const Block& block = *block_;
    if (doc.format == "xlsx") {
      const auto& sheet = doc.worksheet_styles[block.section];
      if (sheet.HasFilterButton({block.row, block.column}))
        insets += gfx::Insets::TLBR(0, sheet.right_to_left ? 16 : 0, 0, sheet.right_to_left ? 0 : 16);
    }
    SetBorder(views::CreateEmptyBorder(insets));
    SetReadOnly(!block.editable);
    SetTextColorId(ui::kColorPrimaryForeground);
    if (word_) SetBackgroundColor((block.paragraph_fill || (block.cell_fill && block.cell_fill->pattern != WordShading::kClear)) ? SK_ColorTRANSPARENT : PaperColor(block));
    else if (doc.format == "pptx" && block.shape >= 0) {
      SetBackgroundColor(SK_ColorTRANSPARENT);
      RemoveHoverEffect();
    } else SetBackgroundColor(ui::kColorPrimaryBackground);
    set_controller(controller);
    if (doc.format != "xlsx") SetFontList(BlockFont(block));

    if (doc.format == "pptx") GetRenderText()->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
    if (word_) {
      // Textfield's hover layer covers the list marker in the paragraph margin.
      RemoveHoverEffect();
      GetRenderText()->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
      GetRenderText()->SetVerticalAlignment(gfx::ALIGN_TOP);
    }
    SetText(DisplayText());
    if (doc.format == "xlsx") {
      const auto& notes = doc.worksheet_styles[block.section].notes;
      if (auto note = notes.find({block.row, block.column}); note != notes.end())
        GetViewAccessibility().SetDescription(note->second.comment.author + u"\n" + note->second.comment.text);
      auto formula = doc.FormulaTooltip(block);
      if (!formula.empty()) SetTooltipText(formula);
    }
    ClearEditHistory();
    GetViewAccessibility().SetName(block.caption.empty()
        ? GetStringUTF16(IDS_CROFFICE_PARAGRAPH) : block.caption);
    ApplyFormatting(block);
  }

  void SetFragment(size_t begin, size_t end) {
    GetRenderText()->SetVerticalAlignment(gfx::ALIGN_TOP);
    fragment_start_ = begin;
    fragment_end_ = end;
    RefreshDisplay();
    ApplyFormatting(*block_);
  }
  size_t fragment_start() const { return fragment_start_; }
  bool fragment() const { return fragment_end_ != SIZE_MAX; }
  std::u16string DocumentText() const {
    if (!fragment()) return std::u16string(GetText());
    auto text = block_->Text();
    size_t start = std::min(fragment_start_, text.size());
    text.replace(start, std::min(fragment_end_, text.size()) - start, GetText());
    return text;
  }
  void DidEditFragment() {
    if (fragment()) fragment_end_ = fragment_start_ + GetText().size();
  }
  gfx::Range DocumentSelection() const {
    auto local = GetSelectedRange();
    return {local.start() + fragment_start_, local.end() + fragment_start_};
  }
  gfx::Range LocalRange(gfx::Range range) const {
    auto local = [&](size_t n) { return std::clamp(n, fragment_start_, fragment_start_ + GetText().size()) - fragment_start_; };
    return {local(range.start()), local(range.end())};
  }
  void SetCommentRange(gfx::Range range) {
    comment_range_ = LocalRange(range);
    SchedulePaint();
  }
  gfx::Range comment_range_;
  void SelectDocumentRange(gfx::Range range) { SetSelectedRange(LocalRange(range)); }
  gfx::SelectionModel DocumentSelectionModel() const {
    if (!fragment()) return GetSelectionModel();
    return {DocumentSelection(), GetSelectionModel().caret_affinity()};
  }
  void RestoreDocumentSelection(const gfx::SelectionModel& model) {
    if (fragment()) SelectSelectionModel({LocalRange(model.selection()), model.caret_affinity()});
    else SelectSelectionModel(model);
  }

  std::u16string DisplayText() const {
    if (fragment()) {
      auto text = block_->Text();
      size_t begin = std::min(fragment_start_, text.size());
      return text.substr(begin, std::min(fragment_end_, text.size()) - begin);
    }
    if (document_->format != "xlsx" || (HasFocus() && block_->editable)) return block_->Text();
    if (auto formula = GridFormula(*document_, *block_); !formula.empty()) return formula;
    auto result = document_->CalculatedValue(*block_);
    auto style = document_->ConditionalStyle(*block_, result);
    return ((style.icon && !style.icon->show_value) || (style.bar && !style.bar->show_value)) ? std::u16string() : SheetDisplayText(*document_, *block_, result, nullptr, &style);
  }

  void RefreshDisplay() {
    if (length_draft) return;
    auto text = DisplayText();
    if (GetText() != text) SetText(text);
    if (document_->format == "xlsx") {
      SetTooltipText(document_->FormulaTooltip(*block_));
      UpdateRunStyles(*block_);
    }
  }

  void ApplyFormatting(const Block& block) {
    if (document_->format != "xlsx") {
      const auto alignment = block.DisplayAlignment();
      SetHorizontalAlignment(alignment == "center" ? gfx::ALIGN_CENTER :
          (alignment == "right" || (alignment == "justified" && block.bidi)) ? gfx::ALIGN_RIGHT : gfx::ALIGN_LEFT);
    }
    const auto font = [&] {
      if (document_->format != "xlsx") return BlockFont(block);
      return SheetFont(*document_, block);
    }();
    if (font.GetFontSize() != GetRenderText()->font_list().GetFontSize() ||
        font.GetPrimaryFont().GetFontName() != GetRenderText()->font_list().GetPrimaryFont().GetFontName())
      SetFontList(font);
    UpdateRunStyles(block);
    UpdateCursorViewPosition();
    PreferredSizeChanged();
    SchedulePaint();
  }

  void RestoreTextStylesIfNeeded() {
    if (text_styles_reset_) {
      UpdateRunStyles(*block_);
      UpdateCursorViewPosition();
      SchedulePaint();
    }
  }

  bool OnMouseWheel(const ui::MouseWheelEvent&) override { return false; }

  ui::Cursor GetCursor(const ui::MouseEvent& event) override {
    if (event.type() != ui::EventType::kMouseDragged && !event.IsShiftDown() && LinkAt(event) >= 0)
      return ui::mojom::CursorType::kHand;
    return views::Textarea::GetCursor(event);
  }

  bool OnMousePressed(const ui::MouseEvent& event) override {
    pressed_link_ = IsLinkPress(event) ? LinkAt(event) : -1;
    press_point_ = event.location();
    return views::Textarea::OnMousePressed(event);
  }

  bool OnMouseDragged(const ui::MouseEvent& event) override {
    bool handled = views::Textarea::OnMouseDragged(event);
    if (ExceededDragThreshold(event.location() - press_point_) || !GetSelectedRange().is_empty())
      pressed_link_ = -1;
    return handled;
  }

  void OnMouseReleased(const ui::MouseEvent& event) override {
    const int pressed = std::exchange(pressed_link_, -1);
    views::Textarea::OnMouseReleased(event);
    if (pressed >= 0 && event.IsOnlyLeftMouseButton() && !event.IsShiftDown() &&
        !ExceededDragThreshold(event.location() - press_point_) && pressed == LinkAt(event))
      follow_bookmark_.Run(block_->link_targets[pressed]);
  }

  void OnMouseCaptureLost() override {
    pressed_link_ = -1;
    views::Textarea::OnMouseCaptureLost();
  }

  gfx::Rect MoveToBookmark(size_t first_run) {
    size_t offset = 0;
    for (const auto& run : block_->runs) {
      if (run.origin >= first_run) break;
      offset += run.text.size();
    }
    RequestFocus();
    SelectDocumentRange(gfx::Range(offset));
    return GetRenderText()->GetUpdatedCursorBounds();
  }

  void RevealSelection(gfx::Range selection) {
    SelectDocumentRange(selection);
    RequestFocus();
    ScrollRectToVisible(GetRenderText()->GetUpdatedCursorBounds());
  }

  size_t CaretLineStart() const {
    auto* render = GetRenderText();
    return fragment_start_ + render->GetTextIndexOfLine(render->GetLineContainingCaret(GetSelectionModel()));
  }

  gfx::Range CaretLineRange() const {
    auto* render = GetRenderText();
    const size_t line = render->GetLineContainingCaret(GetSelectionModel());
    const size_t start = render->GetTextIndexOfLine(line);
    size_t end = render->GetTextIndexOfLine(line + 1);
    const auto text = GetText();
    // A hard break belongs between lines. Leave it intact when replacing a
    // line, and insert before it when appending.
    while (end > start && std::u16string_view(u"\r\n\u2028\u2029").contains(text[end - 1])) --end;
    return {fragment_start_ + start, fragment_start_ + end};
  }

  gfx::Rect CaretInCanvas(views::View* canvas) const {
    return ConvertRectToTarget(this, canvas, GetRenderText()->GetUpdatedCursorBounds());
  }

  void ScrollRectToVisible(const gfx::Rect& rect) override {
    if (word_ && parent() && rect == GetLocalBounds()) {
      // Pointer focus occurs before Textfield places the caret at the click.
      const auto reason = GetFocusReason();
      if (reason == FOCUS_REASON_MOUSE || reason == FOCUS_REASON_TOUCH || reason == FOCUS_REASON_PEN) return;
      gfx::Rect caret = GetRenderText()->GetUpdatedCursorBounds();
      caret.AdjustToFit(ConvertRectToTarget(parent(), this, parent()->GetLocalBounds()));
      views::Textarea::ScrollRectToVisible(caret);
      return;
    }
    views::Textarea::ScrollRectToVisible(rect);
  }

  ui::KeyboardCode LocalArrow(ui::KeyboardCode key) const {
    const auto direction = block_->slide_direction;
    const bool clockwise = direction == Block::TextDirection::kClockwise || direction == Block::TextDirection::kEastAsian;
    if (!fragment() || (!clockwise && direction != Block::TextDirection::kCounterclockwise)) return key;
    switch (key) {
      case ui::VKEY_UP: return clockwise ? ui::VKEY_LEFT : ui::VKEY_RIGHT;
      case ui::VKEY_DOWN: return clockwise ? ui::VKEY_RIGHT : ui::VKEY_LEFT;
      case ui::VKEY_LEFT: return clockwise ? ui::VKEY_DOWN : ui::VKEY_UP;
      case ui::VKEY_RIGHT: return clockwise ? ui::VKEY_UP : ui::VKEY_DOWN;
      default: return key;
    }
  }

  void RunEditingCommand(ui::TextEditCommand command) { ExecuteTextEditCommand(command); }

  std::optional<CellDataBar> data_bar_;
  std::optional<CellIcon> cell_icon_;
  bool length_draft = false;
  const size_t index;
  gfx::Range before;

 protected:
  void OnPaintBackground(gfx::Canvas* canvas) override {
    views::Textarea::OnPaintBackground(canvas);
    if (!HasFocus() || GetReadOnly()) PaintDataBar(*canvas, GetContentsBounds(), data_bar_);
    if (cell_icon_) PaintCellIcon(*canvas, GetContentsBounds(), *cell_icon_);
    libcr::PaintTextHighlights(*canvas, *GetRenderText(), highlights_);
    if (!comment_range_.is_empty()) {
      libcr::TextHighlight mark{comment_range_, GetColorProvider()->GetColor(ui::kColorTextfieldSelectionBackground)};
      libcr::PaintTextHighlights(*canvas, *GetRenderText(), base::span_from_ref(mark));
    }
    if (block_->mark.drawing_text) PaintGlyphShadows(*canvas, *GetRenderText(), *block_);
  }

  void OnPaint(gfx::Canvas* canvas) override {
    auto paint = [&](gfx::Canvas* target) {
      if (has_bold_) {
        libcr::PaintDocumentTextWithBold(target, size(),
            [this](gfx::Canvas* bold) { views::Textarea::OnPaint(bold); });
      } else views::Textarea::OnPaint(target);
      if (block_->mark.drawing_text) PaintGlyphShadows(*target, *GetRenderText(), *block_, true);
      PaintTextLines(*target, *GetRenderText(), double_lines_);
      PaintTabLeaders(*target, *GetRenderText(), leaders_, GetTextColor());
      if (word_) PaintSoftHyphens(GetRenderText(), target, hyphens_);
    };
    if (block_->slide_direction == Block::TextDirection::kEastAsian && block_->shape >= 0)
      PaintEastAsianText(canvas, *GetRenderText(), size(), paint);
    else if (cell_icon_) {
      auto previous = GetRenderText()->display_rect();
      auto text_box = previous;
      text_box.Inset(gfx::Insets::TLBR(0, cell_icon_->rtl ? 0 : 16, 0, cell_icon_->rtl ? 16 : 0));
      GetRenderText()->SetDisplayRect(text_box);
      paint(canvas);
      GetRenderText()->SetDisplayRect(previous);
    } else paint(canvas);
  }

  void OnFocus() override {
    views::Textarea::OnFocus();
    if (document_->format == "xlsx") RefreshDisplay();
    focused_.Run();
  }
  void OnBlur() override {
    views::Textarea::OnBlur();
    if (document_->format == "xlsx" && block_->editable && !length_draft)
      RefreshDisplay();
  }

  bool InsertsWordTab(const ui::KeyEvent& event) const {
    return word_ && !GetReadOnly() && event.key_code() == ui::VKEY_TAB && !event.IsShiftDown() &&
           !event.IsAltDown() && event.IsControlDown() == (block_->column >= 0);
  }
  bool SkipDefaultKeyEventProcessing(const ui::KeyEvent& event) override {
    if (InsertsWordTab(event)) return true;
    if (document_->format == "xlsx" && event.key_code() == ui::VKEY_TAB &&
        !event.IsControlDown() && !event.IsAltDown()) return true;
    return views::Textarea::SkipDefaultKeyEventProcessing(event);
  }
  bool PreHandleKeyPressed(const ui::KeyEvent& event) override {
    if (InsertsWordTab(event) && !IsIMEComposing()) { DoInsertChar(u'\t'); return true; }
    if (document_->format == "xlsx" && event.key_code() == ui::VKEY_RETURN && !event.IsAltDown()) return false;
    if ((word_ || document_->format == "pptx") && event.key_code() == ui::VKEY_RETURN) {
      if (GetReadOnly()) return true;
      if (!event.IsShiftDown() || IsIMEComposing()) return false;
    }
    return views::Textarea::PreHandleKeyPressed(event);
  }

  void OnTextChanged() override {
    // Textfield replaces its entire string and resets range styles to the
    // first character's style, including for provisional and cancelled input.
    text_styles_reset_ = true;
    highlights_.clear();
    views::Textarea::OnTextChanged();
    if (document_->format == "pptx") PreferredSizeChanged();
  }

  void OnThemeChanged() override {
    views::Textarea::OnThemeChanged();
    UpdateRunStyles(*block_);
    UpdateCursorViewPosition();
  }

  gfx::Size CalculatePreferredSize(const views::SizeBounds& available) const override {
    const int width = std::max(32, available.width().value_or(680));
    return {width, MeasureBlock(*block_, width, GetInsets(), word_, GetText(), document_->format != "xlsx")};
  }

  ui::TextEditCommand GetCommandForKeyEvent(const ui::KeyEvent& event) override {
    const auto local = LocalArrow(event.key_code());
    if (local != event.key_code())
      return views::Textarea::GetCommandForKeyEvent(ui::KeyEvent(event.type(), local, event.flags()));
    return views::Textarea::GetCommandForKeyEvent(event);
  }

  void ExecuteTextEditCommand(ui::TextEditCommand command) override {
    if (command == ui::TextEditCommand::UNDO || command == ui::TextEditCommand::REDO) {
      history_.Run(command == ui::TextEditCommand::REDO);
      return;
    }
    views::Textarea::ExecuteTextEditCommand(command);
  }

 private:
  std::u16string GetRenderedTooltipText(const gfx::Point& point) const override {
    if (!block_->link_tips.empty()) {
      auto tip = block_->link_tips.find(LinkAtPoint(point));
      if (tip != block_->link_tips.end()) return tip->second;
    }
    return views::Textarea::GetRenderedTooltipText(point);
  }

  int LinkAt(const ui::MouseEvent& event) const { return LinkAtPoint(event.location()); }
  int LinkAtPoint(const gfx::Point& point) const {
    if (block_->link_targets.empty() ||
        !GetEnabledInViewsSubtree() || IsIMEComposing())
      return -1;
    size_t offset = 0;
    const auto slice = fragment() ? WordFragment(*block_, fragment_start_, fragment_end_).runs : std::vector<Run>();
    for (const auto& run : fragment() ? slice : block_->runs) {
      const size_t end = offset + run.text.size();
      if (run.bookmark_link >= 0 && end > offset && end <= GetText().size()) {
        if (HasBookmark(*document_, *block_, run.bookmark_link) &&
            run.text != u"\t" && TextRangeContains(GetRenderText(), gfx::Range(offset, end), point))
          return run.bookmark_link;
      }
      offset = end;
    }
    return HasBookmark(*document_, *block_, block_->slide_shape_link) ? block_->slide_shape_link : -1;
  }

  void UpdateRunStyles(const Block& block) {
    if (document_->format == "xlsx") {
      if (GetWidget()) {
        auto result = document_->CalculatedValue(block);
        const bool editing = HasFocus() && !GetReadOnly();
        const bool show_formula = !editing && !GridFormula(*document_, block).empty();
        AlignSheetText(*document_, block, *GetRenderText(), editing, result, show_formula);
        std::optional<uint32_t> color;
        const auto style = document_->ConditionalStyle(block, result);
        data_bar_ = style.bar;
        cell_icon_ = editing || show_formula ? std::nullopt : style.icon;
        if (!editing && !show_formula) document_->CellDisplay(block, &color, result, &style);
        SetBackgroundColor(StyleSheetText(*document_, block, *GetRenderText(), style, color));
      }
      text_styles_reset_ = false;
      return;
    }
    if (word_) SetColor(color_utils::IsDark(PaperColor(block)) ? SK_ColorWHITE : SK_ColorBLACK);
    else if (GetWidget()) GetRenderText()->SetColor(GetTextColor());
    if (fragment()) {
      Block source;
      const Block* original = &block;
      if (IsIMEComposing()) {
        source = block;
        source.runs = block.RunsWithText(before, DocumentSelection(), DocumentText(), typing_->At(index, before));
        original = &source;
      }
      auto visible = WordFragment(*original, fragment_start_, fragment_start_ + GetText().size());
      has_bold_ = StyleRuns(GetRenderText(), visible, visible.runs, &leaders_);
      highlights_ = RunHighlights(visible.runs);
      double_lines_ = CollectTextLines(visible.runs, color_utils::IsDark(PaperColor(block)) ? SK_ColorWHITE : SK_ColorBLACK);
      hyphens_ = HyphenStyles(visible, visible.runs, GetFontList(), color_utils::IsDark(PaperColor(block)) ? SK_ColorWHITE : SK_ColorBLACK);
      text_styles_reset_ = false;
      return;
    }
    auto apply = [&](base::span<const Run> runs) {
      has_bold_ = StyleRuns(GetRenderText(), block, runs, &leaders_);
      highlights_ = RunHighlights(runs);
      double_lines_ = CollectTextLines(runs, color_utils::IsDark(PaperColor(block)) ? SK_ColorWHITE : SK_ColorBLACK);
      if (word_) hyphens_ = HyphenStyles(block, runs, GetFontList(), color_utils::IsDark(PaperColor(block)) ? SK_ColorWHITE : SK_ColorBLACK);
    };
    if (IsIMEComposing()) {
      gfx::Range composition;
      auto after = GetSelectedRange();
      if (GetCompositionTextRange(&composition) && composition.IsValid())
        after = gfx::Range(composition.end());
      const auto preview = block.RunsWithText(before, after, GetText(), typing_->At(index, before));
      apply(preview);
    } else {
      apply(block.runs);
    }
    text_styles_reset_ = false;
  }

  size_t fragment_start_ = 0;
  size_t fragment_end_ = SIZE_MAX;
  const raw_ref<const OfficeDocument> document_;
  const raw_ref<const Block> block_;
  const bool word_;
  const raw_ref<const TypingStyle> typing_;
  std::vector<libcr::TextHighlight> highlights_;
  TextLines double_lines_;
  std::vector<HyphenStyle> hyphens_;
  bool has_bold_ = false;
  TabLeaders leaders_;
  bool text_styles_reset_ = false;
  base::RepeatingCallback<void(bool)> history_;
  base::RepeatingCallback<void(const std::string&)> follow_bookmark_;
  base::RepeatingClosure focused_;
  int pressed_link_ = -1;
  gfx::Point press_point_;
};

BEGIN_METADATA(ParagraphField)
END_METADATA

// A field result is presentation text. It must never be written through the
// paragraph editor as if the generated page number were ordinary user input.
class PageText : public views::Button {
  METADATA_HEADER(PageText, views::Button)
 public:
  PageText(const OfficeDocument& doc, const Block& block, const WordPageNumber& page, std::optional<size_t> count,
           const std::map<std::string, WordBookmarkReference>& references,
           base::RepeatingCallback<void(const std::string&)> follow, base::RepeatingClosure focused)
      : follow_(std::move(follow)), focused_(std::move(focused)), targets_(block.link_targets), right_leader_(block.right_leader) {
    auto runs = block.runs;
    std::u16string accessible;
    for (auto& run : runs) {
      // The stored Word result remains available while later pages are measured.
      if (count && (doc.reliable_page_fields || (doc.updated_contents && run.toc_page) || run.dirty_page_field || run.sequence_result || run.text_reference || run.section_field == Run::SectionField::kNumber)) run.text = PageFieldText(run, page, *count, references);
      if (run.bookmark_link >= 0 && !run.text.empty() && run.text != u"\t" &&
          HasBookmark(doc, block, run.bookmark_link)) {
        links_.emplace_back(gfx::Range(accessible.size(), accessible.size() + run.text.size()),
                            run.bookmark_link);
      }
      has_bold_ |= (run.bold || run.complex_bold) && !run.text.empty();
      run_positions_.emplace_back(run.origin, accessible.size());
      accessible += run.text;
    }
    highlights_ = RunHighlights(runs);
    auto foreground = color_utils::IsDark(PaperColor(block)) ? SK_ColorWHITE : SK_ColorBLACK;
    double_lines_ = CollectTextLines(runs, foreground);
    hyphens_ = HyphenStyles(block, runs, BlockFont(block), foreground);
    WordTabWidths(block, runs, {}, &leaders_);
    run_positions_.emplace_back(SIZE_MAX, accessible.size());
    layout_ = std::make_unique<WordFieldLayout>(block, std::move(runs));
    GetViewAccessibility().SetName(accessible);
    if (links_.empty()) {
      SetFocusBehavior(FocusBehavior::NEVER);
      GetViewAccessibility().SetRole(ax::mojom::Role::kStaticText);
    } else {
      SetFocusBehavior(FocusBehavior::ALWAYS);
      GetViewAccessibility().SetRole(ax::mojom::Role::kLink);
      SetCallback(base::BindRepeating(&PageText::Activate, base::Unretained(this)));
    }
  }

  void SetCommentRuns(size_t first, size_t end) {
    auto offset = [&](size_t run) {
      return std::ranges::lower_bound(run_positions_, run, {}, &std::pair<size_t, size_t>::first)->second;
    };
    comment_range_ = gfx::Range(offset(first), offset(end));
    SchedulePaint();
  }

  int HeightForWidth(int width) {
    return layout_->Layout(gfx::Rect(0, 0, width, 100000));
  }

  gfx::Size MeasureStorySpan(int available, bool natural_width) {
    return layout_->MeasureSpan(available, natural_width);
  }

  ui::Cursor GetCursor(const ui::MouseEvent& event) override {
    if (press_point_ && dragged_) return ui::mojom::CursorType::kIBeam;
    if (LinkAt(event.location()) >= 0) return ui::mojom::CursorType::kHand;
    return views::Button::GetCursor(event);
  }

  bool OnMousePressed(const ui::MouseEvent& event) override {
    if (links_.empty() || !event.IsOnlyLeftMouseButton()) return false;
    layout_->Layout(GetContentsBounds());
    press_point_ = event.location();
    anchor_ = TextOffset(*press_point_);
    selection_ = gfx::Range(anchor_);
    dragged_ = false;
    pressed_link_ = IsLinkPress(event) ? LinkAt(*press_point_) : -1;
    SchedulePaint();
    return true;
  }

  bool OnMouseDragged(const ui::MouseEvent& event) override {
    if (!press_point_) return false;
    layout_->Layout(GetContentsBounds());
    selection_ = gfx::Range(anchor_, TextOffset(event.location()));
    if (!dragged_ && (!selection_.is_empty() || ExceededDragThreshold(event.location() - *press_point_))) {
      dragged_ = true;
      RequestFocus();
    }
    SchedulePaint();
    return true;
  }

  void OnMouseReleased(const ui::MouseEvent& event) override {
    auto start = std::exchange(press_point_, std::nullopt);
    int link = std::exchange(pressed_link_, -1);
    if (start && event.IsOnlyLeftMouseButton() && !dragged_ && link >= 0 &&
        !ExceededDragThreshold(event.location() - *start) && link == LinkAt(event.location()))
      follow_.Run(targets_[link]);
  }

  void OnMouseCaptureLost() override {
    press_point_.reset();
    views::Button::OnMouseCaptureLost();
  }

  bool OnKeyPressed(const ui::KeyEvent& event) override {
    if (event.key_code() == ui::VKEY_C && event.IsControlDown() && !selection_.is_empty()) {
      const auto* right = layout_->right();
      std::u16string text(layout_->left()->text());
      if (right) text.append(1, u'\t').append(right->text());
      ui::ScopedClipboardWriter(ui::ClipboardBuffer::kCopyPaste).WriteText(
          text.substr(selection_.GetMin(), selection_.length()));
      return true;
    }
    return views::Button::OnKeyPressed(event);
  }

 protected:
  void OnFocus() override {
    views::Button::OnFocus();
    focused_.Run();
  }

  void PaintButtonContents(gfx::Canvas* canvas) override {
    auto bounds = GetContentsBounds();
    layout_->Layout(bounds);
    auto* left = layout_->left();
    auto* right = layout_->right();
    DrawText(left, 0, canvas);
    if (!right) { PaintTabLeaders(*canvas, *left, leaders_, SK_ColorBLACK); return; }
    DrawText(right, left->text().size() + 1, canvas);
    if (right_leader_ != ParagraphFormat::TabStop::Leader::kNone && left->GetNumLines()) {
      const auto line = left->GetNumLines() - 1;
      const gfx::SelectionModel end(left->text().size(), gfx::CURSOR_BACKWARD);
      const int x = left->GetLineOffset(line).x() + base::ClampCeil(left->GetLineSizeF(end).width());
      const int y = right->display_rect().y() + right->font_list().GetBaseline();
      DrawWordTabLeader(*canvas, right_leader_, x, right->display_rect().x(), y,
                        right->font_list().GetFontSize(), SK_ColorBLACK);
    }
  }

 private:
  // Logical offsets include the tab between the title and the right-aligned page number.
  size_t TextOffset(gfx::Point point) const {
    auto* right = layout_->right();
    if (right && point.y() >= right->display_rect().y() && point.x() >= right->display_rect().x())
      return layout_->left()->text().size() + 1 + right->FindCursorPosition(point).caret_pos();
    return layout_->left()->FindCursorPosition(point).caret_pos();
  }

  int LinkAt(gfx::Point point) {
    if (links_.empty() || !GetEnabledInViewsSubtree() || !GetContentsBounds().Contains(point)) return -1;
    layout_->Layout(GetContentsBounds());
    auto* left = layout_->left();
    const size_t split = left->text().size();
    for (const auto& [range, link] : links_) {
      if (range.end() <= split && TextRangeContains(left, range, point)) return link;
      if (range.start() > split && layout_->right() &&
          TextRangeContains(layout_->right(), gfx::Range(range.start() - split - 1, range.end() - split - 1), point))
        return link;
    }
    return -1;
  }

  void Activate(const ui::Event& event) {
    const int link = event.IsLocatedEvent() ? LinkAt(event.AsLocatedEvent()->location()) : links_.front().second;
    if (link >= 0) follow_.Run(targets_[link]);
  }

  void DrawText(gfx::RenderText* render, size_t offset, gfx::Canvas* canvas) {
    const bool selecting = !selection_.is_empty() && HasFocus();
    render->set_focused(selecting);
    if (selecting) {
      const size_t end = offset + render->text().size();
      const gfx::Range range(std::clamp<size_t>(selection_.GetMin(), offset, end) - offset,
                             std::clamp<size_t>(selection_.GetMax(), offset, end) - offset);
      if (range != render->selection()) render->SelectRange(range);
      render->set_selection_color(GetColorProvider()->GetColor(ui::kColorTextfieldSelectionForeground));
      render->set_selection_background_focused_color(GetColorProvider()->GetColor(ui::kColorTextfieldSelectionBackground));
    }
    libcr::PaintTextHighlights(*canvas, *render, highlights_, offset);
    if (!comment_range_.is_empty()) {
      libcr::TextHighlight mark{comment_range_, GetColorProvider()->GetColor(ui::kColorTextfieldSelectionBackground)};
      libcr::PaintTextHighlights(*canvas, *render, base::span_from_ref(mark), offset);
    }
    if (has_bold_) {
      libcr::PaintDocumentTextWithBold(canvas, size(),
          [render](gfx::Canvas* target) { render->Draw(target); });
    } else {
      render->Draw(canvas);
    }
    PaintTextLines(*canvas, *render, double_lines_, offset);
    PaintSoftHyphens(render, canvas, hyphens_, offset);
  }

  base::RepeatingCallback<void(const std::string&)> follow_;
  base::RepeatingClosure focused_;
  std::vector<std::string> targets_;
  std::vector<std::pair<gfx::Range, int>> links_;
  std::optional<gfx::Point> press_point_;
  size_t anchor_ = 0;
  gfx::Range selection_{0};
  bool dragged_ = false;
  int pressed_link_ = -1;
  std::vector<libcr::TextHighlight> highlights_;
  TextLines double_lines_;
  std::vector<HyphenStyle> hyphens_;
  bool has_bold_ = false;
  ParagraphFormat::TabStop::Leader right_leader_;
  TabLeaders leaders_;
  std::vector<std::pair<size_t, size_t>> run_positions_;
  gfx::Range comment_range_;
  std::unique_ptr<WordFieldLayout> layout_;
};

BEGIN_METADATA(PageText)
END_METADATA

class InlineParagraphView : public views::View {
  METADATA_HEADER(InlineParagraphView, views::View)
 public:
  gfx::Range comment_range_;
  void SetCommentRuns(size_t first, size_t end) {
    comment_range_ = layout_->RunBytes(first, end);
    SchedulePaint();
  }
  InlineParagraphView(std::shared_ptr<WordInlineLayout> layout, const OfficeDocument& doc, const Block& block,
                      base::RepeatingCallback<void(const std::string&)> follow)
      : layout_(std::move(layout)), follow_(std::move(follow)) {
    SetUseDefaultFillLayout(false);
    auto text = layout_->SelectedText(gfx::Range(0, layout_->length()));
    if (!text.empty()) {
      GetViewAccessibility().SetName(text);
      SetFocusBehavior(FocusBehavior::ALWAYS);
    }
    for (const auto& run : block.runs) {
      if (run.bookmark_link >= 0 && HasBookmark(doc, block, run.bookmark_link))
        targets_.try_emplace(run.bookmark_link, block.link_targets[run.bookmark_link]);
    }
    const bool has_controls = std::ranges::any_of(block.pictures, [](const InlinePicture& image) {
      return image.comment || image.checkbox.has_value();
    });
    GetViewAccessibility().SetRole(has_controls ? ax::mojom::Role::kGroup :
        targets_.empty() ? ax::mojom::Role::kStaticText : ax::mojom::Role::kLink);
    if (block.cell_fill && !block.paragraph_fill && block.cell_fill->pattern == WordShading::kClear)
      SetBackground(views::CreateSolidBackground(PaperColor(block)));
  }

  void OnPaint(gfx::Canvas* canvas) override {
    views::View::OnPaint(canvas);
    gfx::Rect clip;
    if (canvas->GetClipBounds(&clip)) {
      clip.Intersect(GetLocalBounds());
      layout_->Paint(canvas, clip, !comment_range_.is_empty() ? comment_range_ : HasFocus() ? selection_ : gfx::Range(0),
                     GetColorProvider()->GetColor(ui::kColorTextfieldSelectionBackground));
    }
  }

  bool OnMousePressed(const ui::MouseEvent& event) override {
    if (!event.IsOnlyLeftMouseButton()) return false;
    RequestFocus();
    press_ = event.location();
    pressed_link_ = IsLinkPress(event) ? layout_->LinkAt(*press_) : -1;
    selection_ = gfx::Range(layout_->CaretAt(*press_));
    SchedulePaint();
    return true;
  }
  bool OnMouseDragged(const ui::MouseEvent& event) override {
    if (!press_) return false;
    selection_.set_end(layout_->CaretAt(event.location()));
    if (ExceededDragThreshold(event.location() - *press_)) pressed_link_ = -1;
    SchedulePaint();
    return true;
  }
  void OnMouseReleased(const ui::MouseEvent& event) override {
    const int link = std::exchange(pressed_link_, -1);
    auto press = std::exchange(press_, {});
    if (press && event.IsOnlyLeftMouseButton() && !ExceededDragThreshold(event.location() - *press) &&
        targets_.contains(link) && layout_->LinkAt(event.location()) == link) follow_.Run(targets_.at(link));
  }
  ui::Cursor GetCursor(const ui::MouseEvent& event) override {
    return targets_.contains(layout_->LinkAt(event.location())) ? ui::mojom::CursorType::kHand : ui::mojom::CursorType::kIBeam;
  }
  bool OnKeyPressed(const ui::KeyEvent& event) override {
    if (event.IsControlDown() && event.key_code() == ui::VKEY_A) {
      selection_ = gfx::Range(0, layout_->length());
      SchedulePaint();
      return true;
    }
    if (event.IsControlDown() && event.key_code() == ui::VKEY_C && !selection_.is_empty()) {
      ui::ScopedClipboardWriter(ui::ClipboardBuffer::kCopyPaste).WriteText(layout_->SelectedText(selection_));
      return true;
    }
    if (event.key_code() == ui::VKEY_RETURN && !targets_.empty()) {
      follow_.Run(targets_.begin()->second);
      return true;
    }
    return views::View::OnKeyPressed(event);
  }

 private:
  std::shared_ptr<WordInlineLayout> layout_;
  base::RepeatingCallback<void(const std::string&)> follow_;
  std::map<int, std::string> targets_;
  std::optional<gfx::Point> press_;
  int pressed_link_ = -1;
  gfx::Range selection_{0};
};
BEGIN_METADATA(InlineParagraphView)
END_METADATA

void PaintOfficeChart(gfx::Canvas& canvas, const OfficeChart& chart, gfx::Rect bounds);

class OfficePicturePainter {
 public:
  OfficePicturePainter(const InlinePicture& picture, PictureLoader& loader, const std::string& svg,
                   std::optional<SlidePictureFill::Tile> tile, base::RepeatingClosure repaint)
      : chart_(picture.chart), source_(picture.source), opacity_(picture.opacity), tile_(tile), repaint_(std::move(repaint)) {
    if (chart_) return;
    if (picture.duotone) {
      const SkColor4f dark = SkColor4f::FromColor((*picture.duotone)[0] | SK_ColorBLACK);
      const SkColor4f light = SkColor4f::FromColor((*picture.duotone)[1] | SK_ColorBLACK);
      // Map source luminance to the two endpoints. Keep the decoded alpha channel.
      const float r = light.fR - dark.fR, g = light.fG - dark.fG, b = light.fB - dark.fB;
      const float matrix[20] = {
          .2126f*r, .7152f*r, .0722f*r, 0, dark.fR,
          .2126f*g, .7152f*g, .0722f*g, 0, dark.fG,
          .2126f*b, .7152f*b, .0722f*b, 0, dark.fB,
          0, 0, 0, 1, 0};
      duotone_ = cc::ColorFilter::MakeMatrix(matrix);
    }
    // The view already occupies its document bounds while the worker decodes.
    loader.Request(svg, picture.size, true, base::BindOnce(&OfficePicturePainter::Loaded, weak_.GetWeakPtr()));
    loader.Request(picture.part, picture.size, false, base::BindOnce(&OfficePicturePainter::Loaded, weak_.GetWeakPtr()));
  }
  void Paint(gfx::Canvas* canvas, gfx::Size size, double vector_scale = 1) {
    if (chart_) { PaintOfficeChart(*canvas, *chart_, gfx::Rect(size)); return; }
    if (source_.IsEmpty() || size.IsEmpty() || opacity_ <= 0) return;
    cc::PaintFlags opacity;
    opacity.setAlphaf(opacity_);
    opacity.setColorFilter(duotone_);
    if (vector_asset_) {
      const auto& vector = vector_asset_->vector;
      auto pixels = libcr::SvgRasterSize(size, vector_scale * canvas->image_scale());
      if (pixels != raster_size_) {
        auto bounds = vector->cullRect();
        SkRect src = SkRect::MakeXYWH(bounds.x() + source_.x() * bounds.width(),
            bounds.y() + source_.y() * bounds.height(), source_.width() * bounds.width(),
            source_.height() * bounds.height());
        SkMatrix matrix = SkMatrix::RectToRect(src, SkRect::MakeWH(pixels.width(), pixels.height()),
                                                SkMatrix::kFill_ScaleToFit);
        auto image = SkImages::DeferredFromPicture(vector, {pixels.width(), pixels.height()},
            &matrix, nullptr, SkImages::BitDepth::kU8, nullptr);
        if (image) {
          raster_ = cc::PaintImageBuilder::WithDefault().set_id(cc::PaintImage::GetNextId())
              .set_image(std::move(image), cc::PaintImage::GetNextContentId()).TakePaintImage();
          raster_size_ = pixels;
        }
      }
      if (raster_) {
        canvas->sk_canvas()->drawImageRect(raster_, SkRect::MakeWH(raster_size_.width(), raster_size_.height()),
            SkRect::MakeWH(size.width(), size.height()), SkSamplingOptions(SkFilterMode::kLinear), &opacity,
            SkCanvas::kStrict_SrcRectConstraint);
        return;
      }
    }
    if (image_.isNull()) return;
    const auto& rep = image_.GetRepresentation(1);
    const auto src = SkRect::MakeXYWH(source_.x() * image_.width(), source_.y() * image_.height(),
                                      source_.width() * image_.width(), source_.height() * image_.height());
    if (tile_) {
      if (tile_->scale_x <= 0 || tile_->scale_y <= 0) return;
      cc::PaintRecorder recorder;
      auto bounds = SkRect::MakeWH(src.width(), src.height());
      recorder.beginRecording()->drawImageRect(rep.paint_image(), src, bounds, SkSamplingOptions(SkFilterMode::kLinear),
                                                nullptr, SkCanvas::kStrict_SrcRectConstraint);
      auto matrix = SkMatrix::ScaleTranslate(tile_->scale_x, tile_->scale_y,
          (size.width() - bounds.width() * tile_->scale_x) * tile_->align_x + tile_->offset_x,
          (size.height() - bounds.height() * tile_->scale_y) * tile_->align_y + tile_->offset_y);
      cc::PaintFlags paint = opacity;
      paint.setShader(cc::PaintShader::MakePaintRecord(recorder.finishRecordingAsPicture(), bounds,
          tile_->mirror_x ? SkTileMode::kMirror : SkTileMode::kRepeat,
          tile_->mirror_y ? SkTileMode::kMirror : SkTileMode::kRepeat, &matrix));
      canvas->DrawRect(gfx::Rect(size), paint);
      return;
    }
    canvas->sk_canvas()->drawImageRect(rep.paint_image(), src, SkRect::MakeWH(size.width(), size.height()),
        SkSamplingOptions(SkFilterMode::kLinear), &opacity, SkCanvas::kStrict_SrcRectConstraint);
  }
 private:
  std::shared_ptr<const OfficeChart> chart_;
  void Loaded(PictureLoader::Result picture) {
    if (picture->vector) vector_asset_ = std::move(picture);
    else if (!picture->bitmap.drawsNothing()) {
      bitmap_asset_ = std::move(picture);
      image_ = gfx::ImageSkia::CreateFrom1xBitmap(bitmap_asset_->bitmap);
    } else return;
    repaint_.Run();
  }
  PictureLoader::Result bitmap_asset_, vector_asset_;
  gfx::ImageSkia image_;
  gfx::RectF source_;
  float opacity_;
  sk_sp<cc::ColorFilter> duotone_;
  std::optional<SlidePictureFill::Tile> tile_;
  gfx::Size raster_size_;
  cc::PaintImage raster_;
  base::RepeatingClosure repaint_;
  base::WeakPtrFactory<OfficePicturePainter> weak_{this};
};

class OfficePictureView : public views::View {
  METADATA_HEADER(OfficePictureView, views::View)
 public:
  OfficePictureView(const InlinePicture& picture, PictureLoader& loader, const std::string& svg = {},
                    std::optional<SlidePictureFill::Tile> tile = {})
      : painter_(picture, loader, svg, tile, base::BindRepeating(&OfficePictureView::SchedulePaint, base::Unretained(this))) {
    SetCanProcessEventsWithinSubtree(false);
    GetViewAccessibility().SetRole(ax::mojom::Role::kImage);
    if (!picture.description.empty()) GetViewAccessibility().SetName(picture.description);
  }
  void SetVectorScale(double scale) {
    if (scale == vector_scale_) return;
    vector_scale_ = scale;
    SchedulePaint();
  }
  void OnPaint(gfx::Canvas* canvas) override { painter_.Paint(canvas, size(), vector_scale_); }
 private:
  double vector_scale_ = 1;
  OfficePicturePainter painter_;
};
BEGIN_METADATA(OfficePictureView)
END_METADATA

void ApplyLineDash(cc::PaintFlags& flags, const SlideGeometry::DashPattern& pattern, float width) {
  using Join = SlideGeometry::DashPattern::Join;
  if (pattern.join == Join::kRound) flags.setStrokeJoin(cc::PaintFlags::kRound_Join);
  if (pattern.join == Join::kBevel) flags.setStrokeJoin(cc::PaintFlags::kBevel_Join);
  if (pattern.join == Join::kMiter) {
    flags.setStrokeJoin(cc::PaintFlags::kMiter_Join);
    flags.setStrokeMiter(pattern.miter);
  }
  if (!pattern.intervals.empty()) {
    auto scaled = pattern.intervals;
    for (auto& length : scaled) length *= width;
    flags.setPathEffect(cc::PathEffect::MakeDash(scaled.data(), scaled.size(), 0));
    return;
  }
  const auto dash = pattern.preset;
  using Dash = SlideGeometry::Dash;
  if (dash == Dash::kSolid) return;
  bool system = dash == Dash::kSystemDot || dash == Dash::kSystemDash ||
                dash == Dash::kSystemDashDot || dash == Dash::kSystemDashDotDot;
  int count = 2;
  float length = 4;
  switch (dash) {
    case Dash::kDot: case Dash::kSystemDot: length = 1; break;
    case Dash::kLongDash: length = 8; break;
    case Dash::kLongDashDot: length = 8; count = 4; break;
    case Dash::kLongDashDotDot: length = 8; count = 6; break;
    case Dash::kDashDot: case Dash::kSystemDashDot: count = 4; break;
    case Dash::kSystemDashDotDot: count = 6; break;
    default: break;
  }
  const float gap = (system ? 1 : 3) * width;
  const float intervals[] = {length * width, gap, width, gap, width, gap};
  flags.setPathEffect(cc::PathEffect::MakeDash(intervals, count, 0));
}

class SlideCellBorder : public views::Border {
 public:
  explicit SlideCellBorder(const SlideCellStyle& style) : style_(style) {}
  gfx::Insets GetInsets() const override { return {}; }
  gfx::Size GetMinimumSize() const override { return {}; }
  void Paint(const views::View& view, gfx::Canvas* canvas) override {
    for (size_t i = 0; i < style_.edges.size(); ++i) {
      const auto& edge = style_.edges[i];
      if (!edge.color || edge.width <= 0) continue;
      cc::PaintFlags flags;
      flags.setAntiAlias(true);
      flags.setColor(*edge.color);
      flags.setStyle(cc::PaintFlags::kStroke_Style);
      flags.setStrokeWidth(edge.width);
      ApplyLineDash(flags, edge.dash, edge.width);
      const float half = edge.width / 2;
      if (i < 2) {
        float x = i == 0 ? half : view.width() - half;
        canvas->sk_canvas()->drawLine(x, 0, x, view.height(), flags);
      } else if (i < 4) {
        float y = i == 2 ? half : view.height() - half;
        canvas->sk_canvas()->drawLine(0, y, view.width(), y, flags);
      } else {
        canvas->sk_canvas()->drawLine(0, i == 4 ? 0 : view.height(), view.width(), i == 4 ? view.height() : 0, flags);
      }
    }
  }
 private:
  SlideCellStyle style_;
};

SkPath SlideShapePath(const SlideGeometry& shape, float w, float h) {
  using Kind = SlideGeometry::Kind;
  const auto box = SkRect::MakeWH(w, h);
  const float side = std::min(w, h);
  switch (shape.kind) {
    case Kind::kLine: return {};
    case Kind::kEllipse: return SkPath::Oval(box);
    case Kind::kActionNext:
    case Kind::kActionPrevious:
    case Kind::kActionHome:
    case Kind::kRectangle: return SkPath::Rect(box);
    case Kind::kRoundedRectangle: {
      const float radius = side * std::clamp(shape.adjustment, 0.f, .5f);
      return SkPath::RRect(box, radius, radius);
    }
    case Kind::kDelay: {
      SkPathBuilder path;
      return path.moveTo(0, 0).arcTo(box, -90, 180, false).lineTo(0, h).close().detach();
    }
    case Kind::kSun: {
      const float radius = .5f - std::clamp(shape.adjustment, .125f, .46875f);
      const float inner = .75f * (.5f - radius * 30274 / 32768);
      const float ray_base = .75f * (.5f - radius * 12540 / 32768);
      SkPathBuilder path;
      path.addOval(SkRect::MakeLTRB((.5f-radius)*w, (.5f-radius)*h, (.5f+radius)*w, (.5f+radius)*h));
      for (int quarter = 0; quarter < 4; ++quarter) {
        auto point = [&](float x, float y) {
          for (int i = 0; i < quarter; ++i) { float old = x; x = 1-y; y = old; }
          return SkPoint{x*w, y*h};
        };
        path.moveTo(point(.5f, 0)).lineTo(point(ray_base + .125f, inner)).lineTo(point(.875f-ray_base, inner)).close();
        path.moveTo(point(3163.f/21600, 3163.f/21600)).lineTo(point(ray_base+.03662f, inner+.03662f))
            .lineTo(point(inner+.03662f, ray_base+.03662f)).close();
      }
      return path.detach();
    }
    case Kind::kPie: {
      auto param = [&](double degrees) {
        const double angle = base::DegToRad(degrees);
        return base::RadToDeg(std::atan2(w * std::sin(angle), h * std::cos(angle)));
      };
      const double start = param(shape.adjustment);
      double sweep = param(shape.head_adjustment) - start;
      if (sweep <= 0) sweep += 360;
      SkPathBuilder path;
      return path.arcTo(box, start, sweep / 2, true).arcTo(box, start + sweep / 2, sweep / 2, false)
          .lineTo(w / 2, h / 2).close().detach();
    }
    case Kind::kCallout: {
      const float dx = shape.adjustment, dy = shape.head_adjustment;
      const SkPoint tip{w * (.5f + dx), h * (.5f + dy)};
      const bool vertical = std::abs(dy) > std::abs(dx);
      const float x1 = w * (dx > 0 ? 7 : 2) / 12, x2 = x1 + w / 4;
      const float y1 = h * (dy > 0 ? 7 : 2) / 12, y2 = y1 + h / 4;
      const float r = side * std::clamp(shape.corner, 0.f, .5f);
      SkPathBuilder path;
      path.moveTo(0, r).arcTo({0, 0}, {r, 0}, r);
      if (vertical && dy <= 0) path.lineTo(x1, 0).lineTo(tip).lineTo(x2, 0);
      path.arcTo({w, 0}, {w, r}, r);
      if (!vertical && dx > 0) path.lineTo(w, y1).lineTo(tip).lineTo(w, y2);
      path.arcTo({w, h}, {w - r, h}, r);
      if (vertical && dy > 0) path.lineTo(x2, h).lineTo(tip).lineTo(x1, h);
      path.arcTo({0, h}, {0, h - r}, r);
      if (!vertical && dx <= 0) path.lineTo(0, y2).lineTo(tip).lineTo(0, y1);
      return path.close().detach();
    }
    case Kind::kTriangle:
      return SkPath::Polygon({{w * std::clamp(shape.adjustment, 0.f, 1.f), 0}, {w, h}, {0, h}}, true);
    case Kind::kDiamond:
      return SkPath::Polygon({{0, h / 2}, {w / 2, 0}, {w, h / 2}, {w / 2, h}}, true);
    case Kind::kHexagon: {
      float inset = std::min(w / 2, side * shape.adjustment);
      return SkPath::Polygon({{inset, 0}, {w - inset, 0}, {w, h / 2}, {w - inset, h}, {inset, h}, {0, h / 2}}, true);
    }
    case Kind::kChevron: {
      const float d = std::clamp(side * shape.adjustment, 0.f, w);
      return SkPath::Polygon({{0, 0}, {w - d, 0}, {w, h / 2}, {w - d, h}, {0, h}, {d, h / 2}}, true);
    }
    case Kind::kParallelogram: {
      const float d = std::clamp(side * shape.adjustment, 0.f, w);
      return SkPath::Polygon({{d, 0}, {w, 0}, {w - d, h}, {0, h}}, true);
    }
    case Kind::kTrapezoid: {
      const float d = std::clamp(side * shape.adjustment, 0.f, w / 2);
      return SkPath::Polygon({{d, 0}, {w - d, 0}, {w, h}, {0, h}}, true);
    }
    case Kind::kLeftArrow:
    case Kind::kRightArrow:
    case Kind::kUpArrow:
    case Kind::kDownArrow:
    case Kind::kLeftRightArrow: {
      const bool vertical = shape.kind == Kind::kUpArrow || shape.kind == Kind::kDownArrow;
      const bool both = shape.kind == Kind::kLeftRightArrow;
      const float length = vertical ? h : w, breadth = vertical ? w : h;
      const float head = std::clamp(side * shape.head_adjustment, 0.f, both ? length / 2 : length);
      const float inset = breadth / 2 * (1 - std::clamp(shape.adjustment, 0.f, 1.f));
      auto point = [&](float along, float across) -> SkPoint {
        if (shape.kind == Kind::kUpArrow) return {across, h - along};
        if (shape.kind == Kind::kDownArrow) return {across, along};
        if (shape.kind == Kind::kLeftArrow) return {w - along, across};
        return {along, across};
      };
      SkPathBuilder path;
      float tail = both ? head : 0;
      path.moveTo(point(tail, inset));
      path.lineTo(point(length - head, inset));
      path.lineTo(point(length - head, 0));
      path.lineTo(point(length, breadth / 2));
      path.lineTo(point(length - head, breadth));
      path.lineTo(point(length - head, breadth - inset));
      path.lineTo(point(tail, breadth - inset));
      if (both) {
        path.lineTo(point(tail, breadth));
        path.lineTo(point(0, breadth / 2));
        path.lineTo(point(tail, 0));
      }
      return path.close().detach();
    }
  }
}

struct ActionButtonSymbol {
  SkPath outline, seams, dark;
};

ActionButtonSymbol SlideActionSymbol(SlideGeometry::Kind kind, float w, float h) {
  using Kind = SlideGeometry::Kind;
  if (kind != Kind::kActionNext && kind != Kind::kActionPrevious && kind != Kind::kActionHome) return {};
  const float half = std::min(w, h) * .375f;
  const float x = w * .5f, y = h * .5f;
  if (kind != Kind::kActionHome) {
    const float d = kind == Kind::kActionNext ? half : -half;
    auto arrow = SkPath::Polygon({{x - d, y - half}, {x + d, y}, {x - d, y + half}}, true);
    return {arrow, {}, arrow};
  }
  // The preset guides divide the centered three-quarter-size icon into sixteenths.
  auto pt = [&](int column, int row) -> SkPoint {
    return {x + (column - 8) * half / 8, y + (row - 8) * half / 8};
  };
  auto outline = SkPath::Polygon({pt(8, 0), pt(11, 3), pt(11, 1), pt(13, 1), pt(13, 5), pt(16, 8),
      pt(14, 8), pt(14, 16), pt(2, 16), pt(2, 8), pt(0, 8)}, true);
  SkPathBuilder seams;
  seams.moveTo(pt(11, 3)).lineTo(pt(13, 5));
  seams.moveTo(pt(2, 8)).lineTo(pt(14, 8));
  seams.moveTo(pt(7, 16)).lineTo(pt(7, 12)).lineTo(pt(9, 12)).lineTo(pt(9, 16));
  SkPathBuilder dark;
  dark.addPath(SkPath::Polygon({pt(8, 0), pt(16, 8), pt(0, 8)}, true));
  dark.addPath(SkPath::Polygon({pt(7, 12), pt(9, 12), pt(9, 16), pt(7, 16)}, true));
  return {outline, seams.detach(), dark.detach()};
}

class SlideGradientBrush {
 public:
  explicit SlideGradientBrush(const SlideGradient& fill)
      : angle_(base::DegToRad(fill.angle)), scaled_(fill.scaled), path_(fill.path), focus_(fill.focus) {
    for (const auto& [pos, color] : fill.stops) {
      colors_.push_back(SkColor4f::FromColor(color));
      positions_.push_back(pos);
    }
  }

  sk_sp<cc::PaintShader> Shader(float width, float height, const SkMatrix* transform = nullptr, const SkPath* shape = nullptr) const {
    if (colors_.empty() || width <= 0 || height <= 0) return nullptr;
    if (path_ != SlideGradient::Path::kLinear) {
      const auto matrix = transform ? *transform : SkMatrix::I();
      if (!cached_ || cached_size_ != gfx::SizeF(width, height) || matrix != cached_matrix_) {
        cached_ = PathShader(width, height, matrix, shape);
        cached_size_ = {width, height};
        cached_matrix_ = matrix;
      }
      return cached_;
    }
    double dx = std::cos(angle_), dy = std::sin(angle_);
    if (scaled_) {
      dx *= width;
      dy *= height;
      double length = std::hypot(dx, dy);
      dx /= length;
      dy /= length;
    }
    double distance = (width * std::abs(dx) + height * std::abs(dy)) / 2;
    const SkPoint points[] = {SkPoint::Make(width / 2 - dx * distance, height / 2 - dy * distance),
                              SkPoint::Make(width / 2 + dx * distance, height / 2 + dy * distance)};
    return cc::PaintShader::MakeLinearGradient(points, colors_.data(), positions_.data(), colors_.size(),
        SkTileMode::kClamp, SkGradient::Interpolation{}, 0, transform);
  }

 private:
  sk_sp<cc::PaintShader> PathShader(float w, float h, const SkMatrix& matrix, const SkPath* shape) const {
    const auto tile = SkRect::MakeWH(w, h);
    SkPath outer = shape && path_ == SlideGradient::Path::kShape ? *shape : SkPath::Rect(tile);
    if (path_ == SlideGradient::Path::kCircle) {
      const float radius = std::hypot(w, h) / 2;
      outer = SkPath::Circle(w / 2, h / 2, radius);
    }
    // For a circular focus Skia interpolates both moving centers and radii continuously.
    if (path_ == SlideGradient::Path::kCircle && focus_.width() * w == focus_.height() * h) {
      const auto center = focus_.CenterPoint();
      return cc::PaintShader::MakeTwoPointConicalGradient({center.x() * w, center.y() * h}, focus_.width() * w / 2,
          {w / 2, h / 2}, std::hypot(w, h) / 2, colors_.data(), positions_.data(), colors_.size(),
          SkTileMode::kClamp, SkGradient::Interpolation{}, 0, &matrix);
    }
    const auto bounds = outer.getBounds();
    if (bounds.isEmpty()) return nullptr;
    const float sx = focus_.width() * w / bounds.width(), sy = focus_.height() * h / bounds.height();
    const float dx = focus_.x() * w - bounds.left() * sx, dy = focus_.y() * h - bounds.top() * sy;
    auto contour = [&](float position) {
      return outer.makeTransform(SkMatrix::ScaleTranslate(std::lerp(sx, 1.f, position), std::lerp(sy, 1.f, position),
                                                          dx * (1 - position), dy * (1 - position)));
    };
    cc::PaintRecorder recorder;
    auto* canvas = recorder.beginRecording();
    cc::PaintFlags paint;
    paint.setBlendMode(SkBlendMode::kSrc);
    paint.setColor(colors_.back());
    canvas->drawRect(tile, paint);
    const auto focus = SkRect::MakeXYWH(focus_.x() * w, focus_.y() * h, focus_.width() * w, focus_.height() * h);
    if (outer.isRect(nullptr) && focus.left() >= 0 && focus.top() >= 0 && focus.right() <= w && focus.bottom() <= h) {
      // A rectangular shade is four linear ramps from the focus to the tile edges.
      auto side = [&](SkPoint a, SkPoint b, SkPoint c, SkPoint d, SkPoint from, SkPoint to) {
        if (from == to) return;
        const SkPoint axis[] = {from, to};
        paint.setColor(SK_ColorWHITE);
        paint.setShader(cc::PaintShader::MakeLinearGradient(axis, colors_.data(), positions_.data(),
                                                            colors_.size(), SkTileMode::kClamp));
        canvas->drawPath(SkPath::Polygon({a, b, c, d}, true), paint);
      };
      const float l = focus.left(), t = focus.top(), r = focus.right(), b = focus.bottom();
      paint.setColor(colors_.front());
      canvas->drawRect(focus, paint);
      side({0, 0}, {w, 0}, {r, t}, {l, t}, {0, t}, {0, 0});
      side({w, 0}, {w, h}, {r, b}, {r, t}, {r, 0}, {w, 0});
      side({w, h}, {0, h}, {l, b}, {r, b}, {0, b}, {0, h});
      side({0, h}, {0, 0}, {l, t}, {l, b}, {l, 0}, {0, 0});
      return cc::PaintShader::MakePaintRecord(recorder.finishRecordingAsPicture(), tile, SkTileMode::kClamp,
                                              SkTileMode::kClamp, &matrix);
    }
    SkPath previous = outer;
    // Rasterize each band once, retaining source alpha and exact stop boundaries.
    for (size_t i = colors_.size() - 1; i > 0; --i) {
      const float span = positions_[i] - positions_[i - 1];
      const int steps = base::ClampCeil(span * 256);
      for (int j = steps; j > 0; --j) {
        const float fraction = float(j - 1) / steps;
        SkPath inner = contour(std::lerp(positions_[i - 1], positions_[i], fraction));
        SkPathBuilder band(SkPathFillType::kEvenOdd);
        band.addPath(previous).addPath(inner);
        const auto& a = colors_[i - 1];
        const auto& b = colors_[i];
        const float t = fraction + .5f / steps;
        paint.setColor(SkColor4f{std::lerp(a.fR, b.fR, t), std::lerp(a.fG, b.fG, t),
                                 std::lerp(a.fB, b.fB, t), std::lerp(a.fA, b.fA, t)});
        canvas->drawPath(band.detach(), paint);
        previous = std::move(inner);
      }
    }
    paint.setColor(colors_.front());
    canvas->drawPath(previous, paint);
    return cc::PaintShader::MakePaintRecord(recorder.finishRecordingAsPicture(), tile, SkTileMode::kClamp,
                                            SkTileMode::kClamp, &matrix);
  }
  double angle_;
  bool scaled_;
  SlideGradient::Path path_;
  gfx::RectF focus_;
  mutable gfx::SizeF cached_size_;
  mutable SkMatrix cached_matrix_ = SkMatrix::I();
  mutable sk_sp<cc::PaintShader> cached_;
  std::vector<SkColor4f> colors_;
  std::vector<float> positions_;
};

void PaintChartMarker(gfx::Canvas& canvas, const OfficeChart::Series& series, gfx::Point point) {
  const int pos = point.x(), end = point.y();
  cc::PaintFlags flags;
  flags.setAntiAlias(true);
  const float radius = series.marker_size * .5f;
  auto draw_marker = [&] {
    if (series.marker_symbol == "square") {
      canvas.sk_canvas()->drawRect(SkRect::MakeLTRB(pos-radius, end-radius, pos+radius, end+radius), flags);
    } else if (series.marker_symbol == "diamond" || series.marker_symbol == "triangle") {
      SkPathBuilder path;
      path.moveTo(pos, end - radius);
      if (series.marker_symbol == "diamond") {
        path.lineTo(pos + radius, end);
        path.lineTo(pos, end + radius);
        path.lineTo(pos - radius, end);
      } else {
        path.lineTo(pos + radius, end + radius);
        path.lineTo(pos - radius, end + radius);
      }
      path.close();
      canvas.DrawPath(path.detach(), flags);
    } else {
      canvas.DrawCircle(gfx::PointF(point), radius, flags);
    }
  };
  if (series.marker_filled) {
    flags.setStyle(cc::PaintFlags::kFill_Style);
    flags.setColor(SK_ColorBLACK | series.marker_fill);
    draw_marker();
  }
  if (series.marker_outlined) {
    flags.setStyle(cc::PaintFlags::kStroke_Style);
    flags.setStrokeWidth(series.marker_outline_width);
    flags.setColor(SK_ColorBLACK | series.marker_outline);
    draw_marker();
  }
}

class ChartLabel {
 public:
  explicit ChartLabel(const OfficeChart::TextStyle& style) : color_(SK_ColorBLACK | style.color), overflow_(style.overflow) {
    const auto& fallback = views::Textfield::GetDefaultFontList();
    const int size = style.pixels ? style.pixels : fallback.GetFontSize();
    const int slant = style.italic ? gfx::Font::ITALIC : gfx::Font::NORMAL;
    const auto weight = style.bold ? gfx::Font::Weight::BOLD : gfx::Font::Weight::NORMAL;
    font_ = style.family.empty() ? fallback.Derive(size - fallback.GetFontSize(), slant, weight) :
        gfx::FontList({style.family}, slant, size, weight);
    rotation_.Rotate(style.rotation);
  }
  gfx::Size Measure(const std::u16string& text) const {
    auto extent = rotation_.MapRect(gfx::RectF(0, 0, gfx::GetStringWidth(text, font_), font_.GetHeight()));
    return {base::ClampCeil(extent.width()), base::ClampCeil(extent.height())};
  }
  void Draw(gfx::Canvas& canvas, const std::u16string& text, gfx::Rect box, int align) const {
    if (box.IsEmpty() || text.empty()) return;
    if (overflow_) {
      auto render = gfx::RenderText::CreateRenderText();
      render->SetText(text);
      render->SetFontList(font_);
      render->SetColor(color_);
      render->SetCursorEnabled(false);
      render->SetMultiline(true);
      render->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
      render->SetHorizontalAlignment(align == gfx::Canvas::TEXT_ALIGN_CENTER ? gfx::ALIGN_CENTER :
          align == gfx::Canvas::TEXT_ALIGN_RIGHT ? gfx::ALIGN_RIGHT : gfx::ALIGN_LEFT);
      canvas.Save();
      if (*overflow_ != TextOverflow::kOverflow) canvas.ClipRect(box);
      canvas.Translate(box.CenterPoint().OffsetFromOrigin());
      canvas.Transform(rotation_);
      const float c = std::abs(rotation_.rc(0, 0)), s = std::abs(rotation_.rc(1, 0));
      const int h = font_.GetHeight();
      int w = box.width(), height = box.height();
      if (!rotation_.IsIdentity()) {
        w = gfx::GetStringWidth(text, font_);
        if (c > .001f) w = std::min(w, base::ClampFloor((box.width() - s*h) / c));
        if (s > .001f) w = std::min(w, base::ClampFloor((box.height() - c*h) / s));
        height = h;
      }
      if (w > 0 && height > 0) {
        render->SetDisplayRect(gfx::Rect(-w / 2, -height / 2, w, height));
        if (render->GetStringSize().height() > height) {
          render->SetVerticalAlignment(gfx::ALIGN_TOP);
          if (*overflow_ == TextOverflow::kEllipsis) {
            render->SetMaxLines(std::max(1, height / std::max(1, h)));
            render->SetElideBehavior(gfx::ELIDE_TAIL);
          }
        }
        render->set_clip_to_display_rect(*overflow_ != TextOverflow::kOverflow);
        render->Draw(&canvas);
      }
      canvas.Restore();
      return;
    }
    if (rotation_.IsIdentity()) {
      canvas.DrawStringRectWithFlags(text, font_, color_, box, align);
      return;
    }
    const float c = std::abs(rotation_.rc(0, 0)), s = std::abs(rotation_.rc(1, 0));
    const int h = font_.GetHeight();
    int w = gfx::GetStringWidth(text, font_);
    if (c > .001f) w = std::min(w, base::ClampFloor((box.width() - s*h) / c));
    if (s > .001f) w = std::min(w, base::ClampFloor((box.height() - c*h) / s));
    if (w <= 0) return;
    canvas.Save();
    canvas.ClipRect(box);
    canvas.Translate(box.CenterPoint().OffsetFromOrigin());
    canvas.Transform(rotation_);
    canvas.DrawStringRectWithFlags(text, font_, color_, {-w/2, -h/2, w, h}, gfx::Canvas::TEXT_ALIGN_CENTER);
    canvas.Restore();
  }
  int height() const { return font_.GetHeight(); }

 private:
  gfx::FontList font_;
  SkColor color_;
  std::optional<TextOverflow> overflow_;
  gfx::Transform rotation_;
};

void PaintOfficeChart(gfx::Canvas& canvas, const OfficeChart& chart, gfx::Rect bounds) {
  if (bounds.IsEmpty() || chart.series.empty() || chart.categories.empty()) return;
  const ChartLabel title(chart.title_style), categories(chart.category_style), values(chart.value_style), legend(chart.text_style);
  const int line = legend.height();
  const int top = chart.title.empty() ? line / 2 : std::min(bounds.height() / 3, title.Measure(chart.title).height() + 6);
  title.Draw(canvas, chart.title, {bounds.x(), bounds.y(), bounds.width(), top}, gfx::Canvas::TEXT_ALIGN_CENTER);
  bounds.Inset(gfx::Insets::TLBR(top, 0, 0, 0));
  gfx::Rect legend_area = bounds;
  std::vector<gfx::Rect> entries;
  if (chart.legend && !bounds.IsEmpty()) {
    using Position = OfficeChart::LegendPosition;
    const auto position = chart.legend_position;
    const bool horizontal = position == Position::kTop || position == Position::kBottom;
    const int max_width = horizontal ? bounds.width() : std::max(1, bounds.width() / 3);
    int x = 0, y = 0, widest = 0;
    for (size_t i = 0; i < (chart.pie ? chart.categories.size() : chart.series.size()); ++i) {
      const int width = std::min(max_width, line + legend.Measure(chart.pie ? chart.categories[i] : chart.series[i].name).width() + 6);
      if (horizontal && x && x + width > max_width) { x = 0; y += line; }
      entries.emplace_back(x, y, width, line);
      widest = std::max(widest, x + width);
      if (horizontal) x += width;
      else y += line;
    }
    const int height = std::min(entries.back().bottom(), horizontal ? std::max(line, bounds.height() / 3) : bounds.height());
    legend_area.set_size({widest, std::min(height, bounds.height())});
    if (horizontal) {
      legend_area.set_x(bounds.CenterPoint().x() - widest / 2);
      const bool bottom_edge = position == Position::kBottom;
      if (bottom_edge) legend_area.set_y(bounds.bottom() - legend_area.height());
      if (!chart.legend_overlay) bounds.Inset(gfx::Insets::TLBR(bottom_edge ? 0 : height, 0, bottom_edge ? height : 0, 0));
    } else {
      const bool left_edge = position == Position::kLeft;
      if (!left_edge) legend_area.set_x(bounds.right() - widest);
      if (position != Position::kTopRight) legend_area.set_y(bounds.CenterPoint().y() - legend_area.height() / 2);
      if (!chart.legend_overlay) bounds.Inset(gfx::Insets::TLBR(0, left_edge ? widest : 0, 0, left_edge ? 0 : widest));
    }
  }
  auto paint_legend = [&] {
    if (!chart.legend) return;
    canvas.Save();
    canvas.ClipRect(legend_area);
    for (size_t i = 0; i < entries.size(); ++i) {
      auto rect = entries[i];
      rect.Offset(legend_area.x(), legend_area.y());
      const auto& series = chart.series[chart.pie ? 0 : i];
      if (chart.pie) {
        const auto rgb = i < series.slice_colors.size() ? series.slice_colors[i] : series.rgb;
        canvas.FillRect({rect.x()+2, rect.y()+line/4, line/2, line/2}, SK_ColorBLACK | rgb);
      } else if (chart.groups[series.plot_group].line) {
        const int y = rect.CenterPoint().y();
        if (series.draw_line)
          canvas.DrawLine(gfx::Point(rect.x()+1, y), gfx::Point(rect.x()+line-1, y), SK_ColorBLACK | series.rgb);
        if (series.marker) PaintChartMarker(canvas, series, {rect.x()+line/2, y});
      } else canvas.FillRect({rect.x() + 2, rect.y() + line / 4, line / 2, line / 2}, SK_ColorBLACK | series.rgb);
      rect.Inset(gfx::Insets::TLBR(0, line, 0, 0));
      legend.Draw(canvas, chart.pie ? chart.categories[i] : series.name, rect, gfx::Canvas::TEXT_ALIGN_LEFT);
    }
    canvas.Restore();
  };
  if (chart.pie) {
    const auto& series = chart.series.front();
    const int side = std::max(0, std::min(bounds.width(), bounds.height()) - 8);
    const auto center = bounds.CenterPoint();
    const SkRect oval = SkRect::MakeXYWH(center.x() - side / 2.f, center.y() - side / 2.f, side, side);
    double largest = 0;
    for (const auto& v : series.values) largest = std::max(largest, std::abs(v.value_or(0)));
    if (largest && side) {
      double total = 0;
      for (const auto& v : series.values) total += std::abs(v.value_or(0)) / largest;
      double angle = chart.first_slice_angle - 90;
      cc::PaintFlags paint;
      paint.setAntiAlias(true);
      for (size_t i = 0; i < series.values.size(); ++i) {
        const double sweep = 360 * (std::abs(series.values[i].value_or(0)) / largest) / total;
        if (!sweep) continue;
        paint.setColor(SK_ColorBLACK | (i < series.slice_colors.size() ? series.slice_colors[i] : series.rgb));
        if (static_cast<float>(sweep) >= 360) canvas.sk_canvas()->drawOval(oval, paint);
        else {
          SkPathBuilder wedge;
          wedge.moveTo(oval.centerX(), oval.centerY()).arcTo(oval, angle, sweep, false).close();
          canvas.DrawPath(wedge.detach(), paint);
        }
        angle += sweep;
      }
    }
    paint_legend();
    return;
  }
  using Grouping = OfficeChart::Grouping;
  const bool percent = chart.grouping == Grouping::kPercentStacked;
  struct Stack { long double positive = 0, negative = 0; };
  struct AxisRange {
    double low = 0, high = 0, step = 0;
    std::optional<double> log_base;
    void Include(double value) {
      if (log_base && value <= 0) return;
      if (log_base && !low) low = value;
      low = std::min(low, value);
      high = std::max(high, value);
    }
    std::vector<double> Ticks() const {
      std::vector<double> ticks;
      if (log_base) {
        const double first = std::ceil(std::log(low) / std::log(*log_base) - 1e-12);
        for (int i = 0; i < 2200; ++i) {
          const double v = std::pow(*log_base, first + i);
          if (!std::isfinite(v) || v / high > 1 + 1e-12) break;
          if (v > 0) ticks.push_back(v);
        }
      } else {
        for (int i = 0; i < 100; ++i) {
          const double v = low + i * step;
          if (v > high + step * 1e-8) break;
          ticks.push_back(v);
        }
      }
      return ticks;
    }
    bool Set(std::optional<double> minimum, std::optional<double> maximum, std::optional<double> unit) {
      if (log_base) {
        const double b = *log_base;
        if (!low) low = 1;
        if (!high) high = b;
        auto rounded = [&](double value, bool up) {
          const double power = std::log(value) / std::log(b);
          const double bound = std::pow(b, up ? std::ceil(power - 1e-12) : std::floor(power + 1e-12));
          return bound > 0 && std::isfinite(bound) ? bound : value;
        };
        low = minimum && *minimum > 0 ? *minimum : rounded(low, false);
        high = maximum && *maximum > 0 ? *maximum : rounded(high, true);
        if (high <= low && !maximum) high = low * b;
        if (high <= low && !minimum) low = high / b;
        return high > low && low > 0 && std::isfinite(high);
      }
      low = minimum.value_or(low);
      high = maximum.value_or(high);
      if (low == high) high = low + 1;
      if (!(high > low) || !std::isfinite(high - low)) return false;
      const double rough = (high - low) / 5;
      const double power = std::pow(10., std::floor(std::log10(rough)));
      step = unit.value_or(0);
      if (step <= 0) step = power * (rough <= power ? 1 : rough <= 2 * power ? 2 : rough <= 5 * power ? 5 : 10);
      if (!step || !std::isfinite(step)) return false;
      if (!minimum) low = std::floor(low / step) * step;
      if (!maximum) high = std::ceil(high / step) * step;
      return std::isfinite(high-low) && high > low;
    }
  };
  std::array<AxisRange, 2> axes;
  axes[0].log_base = chart.log_base;
  if (chart.secondary_axis) axes[1].log_base = chart.secondary_axis->log_base;
  struct GroupData { std::map<size_t, Stack> totals; size_t count = 0; };
  std::vector<GroupData> data(chart.groups.size());
  int left = 0, right = 0;
  gfx::Size category_extent;
  for (const auto& category : chart.categories) category_extent.SetToMax(categories.Measure(category));
  if (!chart.vertical) left = category_extent.width();
  for (const auto& series : chart.series) {
    auto& group = chart.groups[series.plot_group];
    auto& group_data = data[series.plot_group];
    ++group_data.count;
    auto& range = axes[group.secondary];
    for (size_t i = 0; i < std::min(series.values.size(), chart.categories.size()); ++i) {
      if (!series.values[i]) continue;
      const double value = *series.values[i];
      if (group.grouping != Grouping::kClustered) {
        auto& sums = group_data.totals[i];
        (value < 0 ? sums.negative : sums.positive) += value;
      } else range.Include(value);
    }
  }
  for (size_t g = 0; g < data.size(); ++g) {
    const auto& group = chart.groups[g];
    auto& range = axes[group.secondary];
    for (const auto& [index, total] : data[g].totals) {
      const auto divisor = group.grouping == Grouping::kPercentStacked ? total.positive - total.negative : 1;
      if (!divisor) continue;
      range.Include(total.negative / divisor);
      range.Include(total.positive / divisor);
    }
  }
  if (!axes[0].Set(chart.minimum, chart.maximum, chart.major_unit)) return;
  const auto& second = chart.secondary_axis;
  if (second && !axes[1].Set(second->minimum, second->maximum, second->major_unit)) return;
  auto secondary_label = [&](double v) {
    if (!second->format.empty()) {
      if (auto label = OfficeDocument::FormatChartTick(v, second->format, chart.date1904)) return *label;
    }
    return base::FormatDouble(v, 0, 4);
  };
  if (second && chart.vertical) right = std::max(values.Measure(secondary_label(axes[1].low)).width(),
                                                values.Measure(secondary_label(axes[1].high)).width());
  std::unique_ptr<icu::NumberFormat> percent_format;
  if (percent) {
    UErrorCode status = U_ZERO_ERROR;
    percent_format.reset(icu::NumberFormat::createPercentInstance(status));
    if (U_SUCCESS(status) && percent_format) percent_format->setMaximumFractionDigits(2);
  }
  auto axis_label = [&](double value) {
    std::string_view code = chart.axis_format;
    if (code.empty() && chart.source_linked && !percent) code = chart.series.front().source_format;
    if (!code.empty()) {
      if (auto text = OfficeDocument::FormatChartTick(value, code, chart.date1904)) return *text;
    }
    if (!percent_format) return base::FormatDouble(value, 0, 4);
    icu::UnicodeString label;
    percent_format->format(value, label);
    return base::i18n::UnicodeStringToString16(label);
  };
  auto value_extent = values.Measure(axis_label(axes[0].low));
  value_extent.SetToMax(values.Measure(axis_label(axes[0].high)));
  if (chart.vertical) left = value_extent.width();
  left = std::min(left + 6, bounds.width() / 3);
  right = std::min(right + 8, bounds.width() / 3);
  const int bottom = std::min(bounds.height() / 2, (chart.vertical ? category_extent.height() : value_extent.height()) + 6);
  if (chart.vertical && chart.category_style.rotation && !chart.between_categories) {
    const int end_margin = std::min(category_extent.width() / 2, bounds.width() / 4);
    left = std::max(left, end_margin);
    right = std::max(right, end_margin);
  }
  gfx::Rect plot = bounds;
  plot.Inset(gfx::Insets::TLBR(second && !chart.vertical ? line + 3 : 0, left + 4, bottom, right + 4));
  if (plot.IsEmpty()) return;
  auto value_pos = [&](double value, bool secondary = false) {
    const auto& range = axes[secondary];
    value = std::clamp(value, range.low, range.high);
    double t = range.log_base ? (std::log(value) - std::log(range.low)) / (std::log(range.high) - std::log(range.low)) :
                                (value - range.low) / (range.high - range.low);
    if (secondary ? second->reversed : chart.reverse_values) t = 1 - t;
    return chart.vertical ? plot.bottom() - base::ClampRound(t * plot.height()) :
                            plot.x() + base::ClampRound(t * plot.width());
  };
  const int zero = value_pos(0);
  auto tick_mark = [&](OfficeChart::Tick mark, int x, int y, bool horizontal, int outward) {
    using Tick = OfficeChart::Tick;
    if (mark == Tick::kNone) return;
    int a = mark == Tick::kOut ? 0 : -3 * outward;
    int b = mark == Tick::kIn ? 0 : 3 * outward;
    if (a > b) std::swap(a, b);
    canvas.FillRect(horizontal ? gfx::Rect(x + a, y, b - a + 1, 1) :
                                 gfx::Rect(x, y + a, 1, b - a + 1), SK_ColorGRAY);
  };
  auto draw_stroke = [&](const OfficeChart::Stroke& stroke, bool horizontal, int position) {
    if (!stroke.visible) return;
    cc::PaintFlags flags;
    flags.setColor(stroke.color);
    ApplyLineDash(flags, stroke.dash, stroke.width > 0 ? stroke.width : 1.f);
    flags.setStrokeWidth(stroke.width);
    flags.setAntiAlias(true);
    if (horizontal) canvas.DrawLine(gfx::PointF(plot.x(), position), gfx::PointF(plot.right(), position), flags);
    else canvas.DrawLine(gfx::PointF(position, plot.y()), gfx::PointF(position, plot.bottom()), flags);
  };
  for (double value : axes[0].Ticks()) {
    int pos = value_pos(value);
    if (chart.grid) draw_stroke(chart.value_grid_line, chart.vertical, pos);
    if (chart.vertical) {
      tick_mark(chart.value_tick, plot.x(), pos, true, -1);
      values.Draw(canvas, axis_label(value), {bounds.x(), pos - value_extent.height() / 2, left, value_extent.height()}, gfx::Canvas::TEXT_ALIGN_RIGHT);
    } else {
      tick_mark(chart.value_tick, pos, plot.bottom(), false, 1);
      values.Draw(canvas, axis_label(value), {pos - value_extent.width() / 2, plot.bottom() + 3, value_extent.width(), bottom - 3}, gfx::Canvas::TEXT_ALIGN_CENTER);
    }
  }
  if (second) {
    draw_stroke(chart.value_axis_line, !chart.vertical, chart.vertical ? plot.right() : plot.y());
    for (double v : axes[1].Ticks()) {
      const int pos = value_pos(v, true);
      const auto label = secondary_label(v);
      if (chart.vertical) {
        values.Draw(canvas, label, {plot.right()+3, pos-line/2, right, line}, gfx::Canvas::TEXT_ALIGN_LEFT);
      } else {
        const int width = values.Measure(label).width() + 2;
        values.Draw(canvas, label, {pos-width/2, bounds.y(), width, line}, gfx::Canvas::TEXT_ALIGN_CENTER);
      }
    }
  }
  const bool on_ticks = chart.line && !chart.between_categories && chart.categories.size() > 1;
  const double band = double(chart.vertical ? plot.width() : plot.height()) /
                      (chart.categories.size() - (on_ticks ? 1 : 0));
  std::vector<std::optional<gfx::Point>> previous(chart.series.size());
  struct Segment { size_t series; gfx::Point from, to; };
  std::vector<Segment> segments;
  std::vector<std::pair<size_t, gfx::Point>> markers;
  if (chart.category_grid) {
    const size_t lines = chart.categories.size() + (chart.between_categories ? 1 : 0);
    for (size_t i = 0; i < lines; ++i) {
      const int offset = base::ClampRound(band * (i + (on_ticks || chart.between_categories ? 0 : .5)));
      draw_stroke(chart.category_grid_line, !chart.vertical, (chart.vertical ? plot.x() : plot.y()) + offset);
    }
  }
  std::vector<Stack> drawn(chart.groups.size());
  std::vector<size_t> next_slot(chart.groups.size());
  for (size_t i = 0; i < chart.categories.size(); ++i) {
    bool reverse = chart.vertical ? chart.reverse_categories : !chart.reverse_categories;
    const size_t index = reverse ? chart.categories.size() - 1 - i : i;
    double center = (chart.vertical ? plot.x() : plot.y()) + band * (index + (on_ticks ? 0 : .5));
    int pos = base::ClampRound(center);
    int tick = chart.between_categories ? base::ClampRound(center - band / 2) : pos;
    if (chart.vertical) {
      tick_mark(chart.category_tick, tick, zero, false, chart.reverse_values ? -1 : 1);
      const int w = chart.category_style.rotation ? std::min(category_extent.width() + 2, bounds.width()) :
          std::clamp(base::ClampRound(band), 1, bounds.width());
      const int x = std::clamp(pos - w / 2, bounds.x(), bounds.right() - w);
      categories.Draw(canvas, chart.categories[i], {x, plot.bottom() + 3, w, bottom - 3}, gfx::Canvas::TEXT_ALIGN_CENTER);
    } else {
      tick_mark(chart.category_tick, zero, tick, true, chart.reverse_values ? 1 : -1);
      categories.Draw(canvas, chart.categories[i], {bounds.x(), pos - category_extent.height() / 2, left, category_extent.height()}, gfx::Canvas::TEXT_ALIGN_RIGHT);
    }
    std::ranges::fill(drawn, Stack{});
    std::ranges::fill(next_slot, 0u);
    for (size_t j = 0; j < chart.series.size(); ++j) {
      const auto& series = chart.series[j];
      const auto& group = chart.groups[series.plot_group];
      const auto& group_data = data[series.plot_group];
      const size_t slot = next_slot[series.plot_group]++;
      if (i >= series.values.size()) continue;
      if (!series.values[i] && (chart.blanks != OfficeChart::Blanks::kZero || series.nonnumeric.contains(i))) {
        if (group.line && (chart.blanks != OfficeChart::Blanks::kSpan || series.nonnumeric.contains(i))) previous[j].reset();
        continue;
      }
      const double value = series.values[i].value_or(0);
      if (axes[group.secondary].log_base && value <= 0) { previous[j].reset(); continue; }
      auto& stack = drawn[series.plot_group];
      auto& base = value < 0 ? stack.negative : stack.positive;
      const bool stacked = group.grouping != Grouping::kClustered;
      long double divisor = 1;
      if (group.grouping == Grouping::kPercentStacked) {
        auto it = group_data.totals.find(i);
        if (it == group_data.totals.end()) continue;
        divisor = it->second.positive - it->second.negative;
      }
      if (!divisor) continue;
      const int begin = value_pos(stacked ? base / divisor : 0, group.secondary);
      const int end = value_pos((stacked ? (base += value) : value) / divisor, group.secondary);
      if (group.line) {
        gfx::Point point = chart.vertical ? gfx::Point(pos, end) : gfx::Point(end, pos);
        if (previous[j] && series.draw_line) segments.push_back({j, *previous[j], point});
        if (series.marker) markers.emplace_back(j, point);
        previous[j] = point;
        continue;
      }
      const double stride = 1. - group.overlap / 100.;
      const double slots = 1. + (group_data.count - 1) * stride;
      const double thickness = band / (slots + group.gap / 100.);
      int start = base::ClampRound(center + (slot * stride - slots * .5) * thickness);
      int breadth = std::max(1, base::ClampRound(thickness));
      canvas.FillRect(chart.vertical ? gfx::Rect(start, std::min(begin, end), breadth, std::abs(end - begin)) :
                                       gfx::Rect(std::min(begin, end), start, std::abs(end - begin), breadth),
                      SK_ColorBLACK | series.rgb);
    }
  }
  if (chart.between_categories) {
    if (chart.vertical) tick_mark(chart.category_tick, plot.right(), zero, false, chart.reverse_values ? -1 : 1);
    else tick_mark(chart.category_tick, zero, plot.bottom(), true, chart.reverse_values ? 1 : -1);
  }
  int x_axis = chart.vertical ? zero : plot.bottom();
  int y_axis = chart.vertical ? plot.x() : zero;
  draw_stroke(chart.vertical ? chart.category_axis_line : chart.value_axis_line, true, x_axis);
  draw_stroke(chart.vertical ? chart.value_axis_line : chart.category_axis_line, false, y_axis);
  for (const auto& segment : segments) {
    const auto& series = chart.series[segment.series];
    cc::PaintFlags flags;
    flags.setAntiAlias(true);
    flags.setColor(SK_ColorBLACK | series.rgb);
    flags.setStrokeWidth(series.line_width);
    canvas.DrawLine(gfx::PointF(segment.from), gfx::PointF(segment.to), flags);
  }
  for (const auto& [index, point] : markers) PaintChartMarker(canvas, chart.series[index], point);
  paint_legend();
}

class SlideGuideBackground : public views::Background {
 public:
  explicit SlideGuideBackground(const OfficeDocument::SlideViewSettings& settings) : settings_(settings) {}
  void Paint(gfx::Canvas* canvas, views::View* view) const override {
    const auto color = view->GetColorProvider()->GetColor(ui::kColorSysPrimary);
    for (const auto& guide : settings_->visible_guides) {
      const int pos = guide.position;
      if (guide.horizontal) canvas->DrawLine(gfx::Point(0, pos), gfx::Point(view->width(), pos), color);
      else canvas->DrawLine(gfx::Point(pos, 0), gfx::Point(pos, view->height()), color);
    }
  }
 private:
  const raw_ref<const OfficeDocument::SlideViewSettings> settings_;
};

// Let the artwork below the text receive border drags. The interior retains
// the usual hit testing for the text selection, caret, and hyperlinks.
class MovableShapeText : public views::View, public views::MaskedTargeterDelegate {
  METADATA_HEADER(MovableShapeText, views::View)
 public:
  MovableShapeText() { SetEventTargeter(std::make_unique<views::ViewTargeter>(this)); }
  bool GetHitTestMask(SkPath* mask) const override {
    int edge = std::min({3, width() / 4, height() / 4});
    *mask = SkPath::Rect(SkRect::MakeXYWH(edge, edge, width() - 2 * edge, height() - 2 * edge));
    return true;
  }
};
BEGIN_METADATA(MovableShapeText)
END_METADATA

class SlideGeometryView : public views::View, public views::MaskedTargeterDelegate {
  METADATA_HEADER(SlideGeometryView, views::View)
 public:
  SlideGeometryView(const SlideGeometry& geometry, PictureLoader& loader, base::RepeatingClosure select)
      : geometry_(geometry), brush_(geometry.group_gradient ? *geometry.group_gradient : geometry.gradient),
        select_(std::move(select)) {
    if (geometry.picture_fill) {
      const auto& fill = *geometry.picture_fill;
      picture_.emplace(*fill.picture, loader, std::string(), fill.tile,
                       base::BindRepeating(&SlideGeometryView::SchedulePaint, base::Unretained(this)));
    }
    SetCanProcessEventsWithinSubtree(!select_.is_null());
    if (select_) {
      if (geometry.group_frame || geometry.shadow || geometry.kind == SlideGeometry::Kind::kCallout ||
          geometry.dash.join == SlideGeometry::DashPattern::Join::kMiter)
        SetEventTargeter(std::make_unique<views::ViewTargeter>(this));
      SetFocusBehavior(FocusBehavior::ALWAYS);
      GetViewAccessibility().SetRole(ax::mojom::Role::kImage);
      GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_SHAPE));
    } else if (geometry.chart) {
      GetViewAccessibility().SetRole(ax::mojom::Role::kImage);
      GetViewAccessibility().SetName(geometry.chart->title.empty() ? geometry.chart->description : geometry.chart->title);
    } else GetViewAccessibility().SetIsIgnored(true);
  }
  bool OnMousePressed(const ui::MouseEvent& event) override {
    if (!select_ || !event.IsOnlyLeftMouseButton()) return false;
    RequestFocus();
    if (move_) {
      press_ = ConvertPointToTarget(this, parent(), event.location());
      press_screen_ = event.root_location();
    }
    return true;
  }
  void SetMoveCallback(base::RepeatingCallback<void(gfx::Vector2d, bool)> move) {
    move_ = std::move(move);
  }
  bool OnMouseDragged(const ui::MouseEvent& event) override {
    if (!press_) return false;
    dragging_ |= ExceededDragThreshold(event.root_location() - press_screen_);
    if (dragging_) move_.Run(ConvertPointToTarget(this, parent(), event.location()) - *press_, false);
    return true;
  }
  void OnMouseReleased(const ui::MouseEvent& event) override {
    if (press_ && dragging_)
      move_.Run(ConvertPointToTarget(this, parent(), event.location()) - *press_, true);
    press_.reset();
    dragging_ = false;
  }
  void OnMouseCaptureLost() override {
    if (dragging_) move_.Run({}, false);
    press_.reset();
    dragging_ = false;
  }
  void OnFocus() override {
    views::View::OnFocus();
    if (select_) select_.Run();
  }
  void ShowFill(std::optional<uint32_t> color, bool selected) {
    if (override_ == color && selected_ == selected) return;
    override_ = color;
    selected_ = selected;
    SchedulePaint();
  }
  bool GetHitTestMask(SkPath* mask) const override {
    const int pad = Padding();
    const float w = std::max(1, width() - 2 * pad), h = std::max(1, height() - 2 * pad);
    if (geometry_->group_frame) {
      SkPathBuilder border(SkPathFillType::kEvenOdd);
      border.addRect(SkRect::MakeWH(w, h));
      if (w > 10 && h > 10) border.addRect(SkRect::MakeLTRB(5, 5, w - 5, h - 5));
      *mask = border.detach();
    } else if (geometry_->kind == SlideGeometry::Kind::kCallout) {
      auto size = geometry_->local_size;
      auto matrix = SkMatrix::ScaleTranslate(w / size.width(), h / size.height(), pad, pad);
      *mask = SlideShapePath(*geometry_, size.width(), size.height()).makeTransform(matrix);
    } else {
      *mask = SkPath::Rect(SkRect::MakeXYWH(pad, pad, w, h));
    }
    return true;
  }
  void PositionConnector(const OfficeDocument& doc, const OfficeDocument::SlideConnection& connection,
                         int moving = -1, gfx::Vector2d preview = {}) {
    auto offset = [&](int shape) {
      auto delta = doc.SlideOffset(shape, doc.shape_offsets);
      if (moving >= 0 && doc.MovesWith(shape, moving)) delta += preview;
      return delta;
    };
    auto first = offset(connection.start_shape), last = offset(connection.end_shape);
    gfx::Size size = geometry_->size;
    gfx::Transform transform;
    auto start = doc.SlideEndpoint(connection, true), end = doc.SlideEndpoint(connection, false);
    if (first == last && start == connection.start && end == connection.end) {
      transform = doc.slide_transforms.at(geometry_->shape);
      auto delta = first - doc.SlideOffset(geometry_->shape, doc.shape_offsets);
      transform.PostTranslate(delta.x(), delta.y());
    } else {
      start.Offset(first.x(), first.y());
      end.Offset(last.x(), last.y());
      const auto axis = end - start;
      if (geometry_->bent_connector) {
        size = gfx::Size(base::ClampRound(std::abs(axis.x())), base::ClampRound(std::abs(axis.y())));
        transform.Translate(start.x(), start.y());
        transform.Scale(size.width() ? axis.x() / size.width() : 1, size.height() ? axis.y() / size.height() : 1);
      } else {
      const double length = std::hypot(axis.x(), axis.y());
      size = gfx::Size(length ? std::max(1, base::ClampRound(length)) : 0, 0);
      transform.Translate(start.x(), start.y());
      transform.Rotate(std::atan2(axis.y(), axis.x()) * 180. / 3.141592653589793);
      if (size.width()) transform.Scale(length / size.width(), 1);
      }
    }
    const int pad = Padding();
    SetBounds(0, 0, size.width() + 2 * pad, size.height() + 2 * pad);
    transform.Translate(-pad, -pad);
    SetTransform(transform);
  }
  int Padding() const {
    const auto& shape = *geometry_;
    double extent = 0;
    if (shape.bent_connector) extent = std::max({0.f, -shape.adjustment, shape.adjustment - 1}) * shape.size.width();
    if (shape.kind == SlideGeometry::Kind::kCallout)
      extent = std::max({0., (std::abs(shape.adjustment) - .5) * shape.size.width(),
                         (std::abs(shape.head_adjustment) - .5) * shape.size.height()});
    if (shape.shadow)
      extent += std::hypot(shape.shadow->x, shape.shadow->y) + 1.5 * shape.shadow->blur;
    if (shape.surface) extent += std::max(std::abs(shape.surface->depth_x), std::abs(shape.surface->depth_y));
    extent += shape.contour_width / 2;
    if (!geometry_->stroke) return base::ClampCeil(std::min(extent, 32768.));
    const auto width = [&](const SlideGeometry::LineEnd& end) {
      return end.kind == SlideGeometry::LineEnd::kNone ? 1.f : end.width + 1;
    };
    const float join = shape.dash.join == SlideGeometry::DashPattern::Join::kMiter ? shape.dash.miter : 1.f;
    return base::ClampCeil(std::min(32768., extent +
        shape.stroke_width * std::max({width(shape.head), width(shape.tail), join}) / 2));
  }
  sk_sp<cc::PaintShader> FillShader(const SkPath& contour, SkMatrix placement, float w, float h) const {
    const auto& shape = *geometry_;
    if (shape.pattern_fill) {
      const auto& fill = *shape.pattern_fill;
      placement.preConcat(gfx::TransformToFlattenedSkMatrix(shape.group_to_local));
      return PatternShader(fill, fill.foreground, fill.background, &placement);
    }
    const auto* per_shape = &contour;
    const auto& gradient = shape.group_gradient ? *shape.group_gradient : shape.gradient;
    if (gradient.stops.empty()) return nullptr;
    if (shape.group_gradient) {
      placement.preConcat(gfx::TransformToFlattenedSkMatrix(shape.group_to_local));
      w = shape.group_extent.width();
      h = shape.group_extent.height();
      per_shape = nullptr;
    }
    if (gradient.rotate_with_shape) return brush_.Shader(w, h, &placement, per_shape);

    // For a rotated group, the extent covers the whole group, even when the
    // current view only draws part of its gradient.
    const auto view_to_slide = gfx::TransformToFlattenedSkMatrix(GetTransform());
    const auto units_to_slide = SkMatrix::Concat(view_to_slide, placement);
    const auto bounds = units_to_slide.mapRect(SkRect::MakeWH(w, h));
    SkMatrix slide_to_view;
    if (bounds.isEmpty() || !view_to_slide.invert(&slide_to_view)) return nullptr;
    slide_to_view.preTranslate(bounds.left(), bounds.top());
    SkPath projected;
    if (per_shape && gradient.path == SlideGradient::Path::kShape) {
      auto local = units_to_slide;
      local.postTranslate(-bounds.left(), -bounds.top());
      projected = contour.makeTransform(local);
      per_shape = &projected;
    }
    return brush_.Shader(bounds.width(), bounds.height(), &slide_to_view, per_shape);
  }

  void OnPaint(gfx::Canvas* canvas) override {
    const auto& shape = *geometry_;
    if (shape.chart) {
      PaintOfficeChart(*canvas, *shape.chart, GetLocalBounds());
      return;
    }
    cc::PaintFlags flags;
    flags.setAntiAlias(true);
    auto draw = [&](uint32_t rgb, bool outline, bool contour_only = false) {
      flags.setColor(rgb);
      flags.setStyle(outline ? cc::PaintFlags::kStroke_Style : cc::PaintFlags::kFill_Style);
      flags.setStrokeWidth(contour_only ? shape.contour_width : shape.stroke_width);
      if (contour_only) flags.setPathEffect(nullptr);
      else if (outline) ApplyLineDash(flags, shape.dash, shape.stroke_width);
      const int pad = Padding();
      SkRect box = SkRect::MakeXYWH(pad, pad, width() - 2 * pad, height() - 2 * pad);
      // Place() absorbs group scale into the view for native text editing.
      // Evaluate DrawingML shape guides in the child coordinate system.
      const float sx = shape.size.width() / shape.local_size.width();
      const float sy = shape.size.height() / shape.local_size.height();
      const float w = sx > 0 ? box.width() / sx : 0, h = sy > 0 ? box.height() / sy : 0;
      auto matrix = SkMatrix::Scale(sx, sy);
      matrix.postTranslate(box.left(), box.top());
      if (picture_ && !outline && !override_) {
        SkPathBuilder clip;
        if (shape.paths.empty()) clip.addPath(SlideShapePath(shape, w, h));
        else for (const auto& path : shape.paths) if (path.fill) clip.addPath(path.contour);
        canvas->Save();
        canvas->sk_canvas()->concat(SkM44(matrix));
        canvas->sk_canvas()->clipPath(clip.detach(), SkClipOp::kIntersect, true);
        const auto& image = *shape.picture_fill;
        canvas->Translate(gfx::Vector2d(image.picture_origin.x(), image.picture_origin.y()));
        picture_->Paint(canvas, image.picture->size);
        canvas->Restore();
        return;
      }
      if (!shape.paths.empty()) {
        for (const auto& path : shape.paths) {
          if (contour_only ? !path.fill : outline ? !path.stroke : !path.fill) continue;
          flags.setShader(outline || override_ ? nullptr : FillShader(path.contour, matrix, w, h));
          canvas->sk_canvas()->drawPath(path.contour.makeTransform(matrix), flags);
        }
        return;
      }
      if (shape.kind != SlideGeometry::Kind::kLine) {
        const auto contour = SlideShapePath(shape, w, h);
        flags.setShader(outline || override_ ? nullptr : FillShader(contour, matrix, w, h));
        const auto symbol = SlideActionSymbol(shape.kind, w, h);
        auto paint = [&](const SkPath& path) { canvas->sk_canvas()->drawPath(path.makeTransform(matrix), flags); };
        if (symbol.outline.isEmpty() || outline) {
          paint(contour);
          if (!contour_only && !symbol.outline.isEmpty()) {
            paint(symbol.outline);
            if (!symbol.seams.isEmpty()) paint(symbol.seams);
          }
        } else {
          auto excluding = [](const SkPath& outer, const SkPath& inner) {
            SkPathBuilder path(SkPathFillType::kEvenOdd);
            return path.addPath(outer).addPath(inner).detach();
          };
          paint(excluding(contour, symbol.outline));
          auto shaded = [&](const SkPath& path, float darkness) {
            flags.setColorFilter(cc::ColorFilter::MakeBlend({0, 0, 0, darkness}, SkBlendMode::kSrcATop));
            paint(path);
            flags.setColorFilter(nullptr);
          };
          if (shape.kind == SlideGeometry::Kind::kActionHome) shaded(excluding(symbol.outline, symbol.dark), .2f);
          shaded(symbol.dark, .4f);
        }
        return;
      }
      using End = SlideGeometry::LineEnd;
      auto* sk = canvas->sk_canvas();
      const float dx = box.width(), dy = box.height();
      const float distance = std::hypot(dx, dy);
      if (!distance) return;
      const float ux = dx / distance, uy = dy / distance;
      const float scale = std::min<float>(shape.stroke_width, distance /
          ((shape.head.kind == End::kNone ? 0 : shape.head.length) +
           (shape.tail.kind == End::kNone ? 0 : shape.tail.length) + 1));
      auto trim = [&](const End& end) {
        if (end.kind == End::kNone || end.kind == End::kArrow) return 0.f;
        return scale * end.length * (end.kind == End::kStealth ? .65f : 1.f);
      };
      float head_x = ux, head_y = uy, tail_x = ux, tail_y = uy;
      if (shape.bent_connector && dx && dy) {
        const float bend = box.left() + shape.adjustment * dx;
        const float first = bend - box.left(), last = box.right() - bend;
        head_x = first ? std::copysign(1.f, first) : 0;
        tail_x = last ? std::copysign(1.f, last) : 0;
        head_y = first ? 0 : 1;
        tail_y = last ? 0 : 1;
        SkPathBuilder path;
        path.moveTo(box.left() + head_x * trim(shape.head), box.top() + head_y * trim(shape.head));
        if (first) path.lineTo(bend, box.top());
        if (last) path.lineTo(bend, box.bottom());
        path.lineTo(box.right() - tail_x * trim(shape.tail), box.bottom() - tail_y * trim(shape.tail));
        sk->drawPath(path.detach(), flags);
      } else sk->drawLine(box.left() + ux * trim(shape.head), box.top() + uy * trim(shape.head),
                          box.right() - ux * trim(shape.tail), box.bottom() - uy * trim(shape.tail), flags);
      flags.setPathEffect(nullptr);
      auto marker = [&](const End& end, bool tail) {
        if (end.kind == End::kNone) return;
        sk->save();
        sk->translate(tail ? box.right() : box.left(), tail ? box.bottom() : box.top());
        sk->rotate(std::atan2(tail ? tail_y : head_y, tail ? tail_x : head_x) * 180 / 3.14159265f + (tail ? 180.f : 0.f));
        const float length = end.length * scale, half = end.width * scale / 2;
        flags.setStyle(end.kind == End::kArrow ? cc::PaintFlags::kStroke_Style : cc::PaintFlags::kFill_Style);
        if (end.kind == End::kOval) sk->drawOval(SkRect::MakeLTRB(0, -half, length, half), flags);
        else {
          SkPathBuilder path;
          path.moveTo(end.kind == End::kDiamond ? length / 2 : length, -half);
          path.lineTo(0, 0);
          path.lineTo(end.kind == End::kDiamond ? length / 2 : length, half);
          if (end.kind == End::kStealth) path.lineTo(.65f * length, 0);
          if (end.kind == End::kDiamond) path.lineTo(length, 0);
          if (end.kind != End::kArrow) path.close();
          sk->drawPath(path.detach(), flags);
        }
        sk->restore();
      };
      marker(shape.head, false);
      marker(shape.tail, true);
    };
    if (shape.shadow)
      canvas->sk_canvas()->saveLayer(ShadowLayer(*shape.shadow, GetTransform(),
          cc::DropShadowPaintFilter::ShadowMode::kDrawShadowAndForeground));
    if (shape.inner_shadow) canvas->sk_canvas()->saveLayer(InnerShadowLayer(*shape.inner_shadow, true));
    auto surface = [&](bool front) {
      if (!shape.surface) return;
      const auto& face = *shape.surface;
      const float pad = Padding();
      const float w = width() - 2 * pad, h = height() - 2 * pad;
      const float rim = std::min({face.bevel_width, w / 2, h / 2});
      if (front && rim <= 0) return;
      std::array<SkPoint, 4> outer{{{pad, pad}, {pad+w, pad}, {pad+w, pad+h}, {pad, pad+h}}};
      auto inner = outer;
      for (size_t i = 0; i < 4; ++i) {
        if (front) inner[i].offset(i == 0 || i == 3 ? rim : -rim, i < 2 ? rim : -rim);
        else inner[i].offset(face.depth_x, face.depth_y);
      }
      const float strength = face.bevel_height / std::max(.01f, face.bevel_height + rim);
      const float side_length = std::hypot(face.depth_x, face.depth_y);
      if (!front && !side_length) return;
      const std::array<float, 4> illumination = {-face.light_y, face.light_x, face.light_y, -face.light_x};
      cc::PaintFlags paint;
      paint.setAntiAlias(true);
      for (size_t i = 0; i < 4; ++i) {
        const size_t next = (i + 1) % 4;
        auto strip = [&](SkColor color, float from, float to) {
          auto edge = [&](size_t k, float t) {
            return SkPoint::Make(outer[k].x() + (inner[k].x() - outer[k].x()) * t,
                                 outer[k].y() + (inner[k].y() - outer[k].y()) * t);
          };
          SkPathBuilder path;
          path.moveTo(edge(i, from)).lineTo(edge(next, from)).lineTo(edge(next, to)).lineTo(edge(i, to)).close();
          paint.setColor(color);
          canvas->DrawPath(path.detach(), paint);
        };
        const auto shade = illumination[i] >= 0 ? SK_ColorWHITE : SK_ColorBLACK;
        if (front) {
          const int bands = face.soft_round ? std::clamp(base::ClampCeil(rim), 1, 12) : 1;
          for (int band = 0; band < bands; ++band) {
            const float from = float(band) / bands, to = float(band+1) / bands;
            const float normal = face.soft_round ? std::sqrt(1.f - from * from) : 1.f;
            strip(SkColorSetA(shade, base::ClampRound(180 * strength * normal *
                  (.2 + .8 * std::abs(illumination[i])))), from, to);
          }
        } else {
          strip(face.side_color.value_or(override_.value_or(shape.fill.value_or(0xff777777))) | SK_ColorBLACK, 0, 1);
          if (face.back_height > 0 && face.back_width > 0)
            strip(SkColorSetA(shade, 64), std::max(0.f, 1 - face.back_height / side_length), 1);
        }
      }
    };
    surface(false);
    if (override_) draw(SkColorSetA(*override_, 255), false);
    else if ((picture_ || shape.fill || shape.pattern_fill || shape.group_gradient || !shape.gradient.stops.empty()) && shape.kind != SlideGeometry::Kind::kLine)
      draw(shape.fill.value_or(SK_ColorWHITE), false);
    surface(true);
    if (shape.stroke) draw(*shape.stroke, true);
    if (shape.contour_color && shape.kind != SlideGeometry::Kind::kLine) draw(*shape.contour_color, true, true);
    if (shape.inner_shadow) canvas->Restore();
    if (shape.shadow) canvas->Restore();
    if (selected_) {
      auto selected_box = GetLocalBounds();
      selected_box.Inset(Padding());
      canvas->DrawRect(gfx::RectF(selected_box), GetColorProvider()->GetColor(ui::kColorSysPrimary));
    }
  }
 private:
  std::optional<OfficePicturePainter> picture_;
  raw_ref<const SlideGeometry> geometry_;
  SlideGradientBrush brush_;
  base::RepeatingCallback<void(gfx::Vector2d, bool)> move_;
  std::optional<gfx::Point> press_;
  gfx::Point press_screen_;
  bool dragging_ = false;
  base::RepeatingClosure select_;
  std::optional<uint32_t> override_;
  bool selected_ = false;
};
BEGIN_METADATA(SlideGeometryView)
END_METADATA

// Large slides keep their original canvas. Only focused paragraphs need a
// native editor; idle paragraphs use the same font and run styling for paint.
class SlideParagraphView : public views::View {
  METADATA_HEADER(SlideParagraphView, views::View)
 public:
  using Follow = base::RepeatingCallback<void(const std::string&)>;
  SlideParagraphView(const Block& block, base::RepeatingClosure activate, Follow follow = {})
      : block_(block), activate_(std::move(activate)), follow_(std::move(follow)) {
    SetUseDefaultFillLayout(true);
    SetFocusBehavior(activate_ ? FocusBehavior::ALWAYS : FocusBehavior::NEVER);
    if (!activate_ && (!follow_ || block.link_targets.empty())) SetCanProcessEventsWithinSubtree(false);
    GetViewAccessibility().SetRole(ax::mojom::Role::kStaticText);
    auto text = block.Text();
    GetViewAccessibility().SetName(text.empty() ? GetStringUTF16(IDS_CROFFICE_PARAGRAPH) : text);
  }
  void OnFocus() override {
    views::View::OnFocus();
    if (activate_ && children().empty()) activate_.Run();
  }
  bool OnMousePressed(const ui::MouseEvent& event) override {
    if (follow_) {
      pressed_ = IsLinkPress(event) ? LinkAt(event.location()) : -1;
      return pressed_ >= 0;
    }
    if (!activate_ || !event.IsOnlyLeftMouseButton() || !children().empty()) return false;
    activate_.Run();
    return true;
  }
  void OnMouseReleased(const ui::MouseEvent& event) override {
    int link = std::exchange(pressed_, -1);
    if (follow_ && link >= 0 && link == LinkAt(event.location()))
      follow_.Run(block_->link_targets[link]);
  }
  ui::Cursor GetCursor(const ui::MouseEvent& event) override {
    return LinkAt(event.location()) >= 0 ? ui::mojom::CursorType::kHand : views::View::GetCursor(event);
  }
  std::u16string GetRenderedTooltipText(const gfx::Point& point) const override {
    auto it = block_->link_tips.find(LinkAt(point));
    return it == block_->link_tips.end() ? std::u16string() : it->second;
  }
  gfx::Size CalculatePreferredSize(const views::SizeBounds& available) const override {
    if (!children().empty()) return children().front()->GetPreferredSize(available);
    const int width = std::max(32, available.width().value_or(680));
    return {width, MeasureBlock(*block_, width, Insets(), false, block_->Text(), true)};
  }
  void OnPaint(gfx::Canvas* canvas) override {
    if (!children().empty()) return;
    bool bold = false;
    auto text = LayoutText(bold);
    libcr::PaintTextHighlights(*canvas, *text, RunHighlights(block_->runs));
    PaintGlyphShadows(*canvas, *text, *block_);
    if (bold) libcr::PaintDocumentTextWithBold(canvas, size(), [&](gfx::Canvas* target) { text->Draw(target); });
    else text->Draw(canvas);
    PaintGlyphShadows(*canvas, *text, *block_, true);
    PaintTextLines(*canvas, *text, CollectTextLines(block_->runs, SK_ColorBLACK));
  }
 private:
  int LinkAt(gfx::Point point) const {
    if (!follow_ || block_->link_targets.empty()) return -1;
    bool bold;
    auto text = LayoutText(bold);
    size_t begin = 0;
    for (const auto& run : block_->runs) {
      const size_t end = begin + run.text.size();
      if (run.bookmark_link >= 0 && TextRangeContains(text.get(), gfx::Range(begin, end), point)) return run.bookmark_link;
      begin = end;
    }
    return block_->slide_shape_link;
  }
  std::unique_ptr<gfx::RenderText> LayoutText(bool& bold) const {
    auto text = gfx::RenderText::CreateRenderText();
    text->SetFontList(BlockFont(*block_));
    text->SetCursorEnabled(false);
    text->SetMultiline(true);
    text->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
    text->SetText(block_->Text());
    text->SetColor(SK_ColorBLACK);
    const auto alignment = block_->DisplayAlignment();
    text->SetHorizontalAlignment(alignment == "center" ? gfx::ALIGN_CENTER :
                                 alignment == "right" ? gfx::ALIGN_RIGHT : gfx::ALIGN_LEFT);
    gfx::Rect area = GetLocalBounds();
    area.Inset(Insets());
    text->SetDisplayRect(area);
    bold = StyleRuns(text.get(), *block_, block_->runs);
    return text;
  }
  gfx::Insets Insets() const { return block_->shape >= 0 ? gfx::Insets() : gfx::Insets::VH(4, 6); }
  const raw_ref<const Block> block_;
  base::RepeatingClosure activate_;
  Follow follow_;
  int pressed_ = -1;
};
BEGIN_METADATA(SlideParagraphView)
END_METADATA

class CellListButton : public views::MenuButton, public ui::SimpleMenuModel::Delegate {
  METADATA_HEADER(CellListButton, views::MenuButton)
 public:
  CellListButton(const OfficeDocument& document, size_t index, const CellValidation& rule,
                 base::RepeatingCallback<void(const std::u16string&)> select)
      : views::MenuButton(base::BindRepeating(&CellListButton::Open, base::Unretained(this))),
        document_(document), rule_(rule), address_{document.blocks[index].row, document.blocks[index].column}, select_(std::move(select)) {
    SetPreferredSize(gfx::Size(24, 26));
    SetImageModel(STATE_NORMAL, ui::ImageModel::FromVectorIcon(vector_icons::kCaretDownOldIcon, ui::kColorIcon, 14));
    GetViewAccessibility().SetName(document.blocks[index].caption);
    GetViewAccessibility().SetHasPopup(ax::mojom::HasPopup::kMenu);
  }
  ~CellListButton() override = default;
  void Open(const ui::Event& event) {
    if (runner_ && runner_->IsRunning()) return;
    runner_.reset();
    menu_.Clear();
    rule_->VisitChoices(*document_, address_, [&](const std::u16string& value) {
      if (!value.empty()) menu_.AddItem(menu_.GetItemCount() + 1, value);
      return true;
    });
    if (!menu_.GetItemCount()) return;
    runner_ = std::make_unique<views::MenuRunner>(&menu_, views::MenuRunner::COMBOBOX);
    runner_->RunMenuAt(GetWidget(), button_controller(), GetBoundsInScreen(), views::MenuAnchorPosition::kTopLeft,
                       ui::GetMenuSourceTypeForEvent(event));
  }
 private:
  void ExecuteCommand(int command, int) override { select_.Run(menu_.GetLabelAt(command - 1)); }
  const raw_ref<const OfficeDocument> document_;
  const raw_ref<const CellValidation> rule_;
  const CellAddress address_;
  base::RepeatingCallback<void(const std::u16string&)> select_;
  ui::SimpleMenuModel menu_{this};
  std::unique_ptr<views::MenuRunner> runner_;
};
BEGIN_METADATA(CellListButton)
END_METADATA

class SheetFilterButton : public views::MenuButton, public ui::SimpleMenuModel::Delegate {
  METADATA_HEADER(SheetFilterButton, views::MenuButton)
 public:
  using Apply = base::RepeatingCallback<void(SheetValueFilter)>;
  SheetFilterButton(const OfficeDocument& document, size_t sheet, const WorksheetStyles::Filter& filter, int column, Apply apply)
      : views::MenuButton(base::BindRepeating(&SheetFilterButton::Open, base::Unretained(this))),
        document_(document), sheet_(sheet), filter_(filter), column_(column), apply_(std::move(apply)) {
    SetBorder(views::CreateEmptyBorder(gfx::Insets()));
    SetHorizontalAlignment(gfx::ALIGN_CENTER);
    SetBackground(views::CreateSolidBackground(ui::kColorSysSurface));
    const bool active = filter.criteria.contains(column);
    SetImageModel(STATE_NORMAL, ui::ImageModel::FromVectorIcon(active ? vector_icons::kFilterOldIcon : vector_icons::kCaretDownOldIcon,
        active ? ui::kColorSysPrimary : ui::kColorIcon, 12));
    auto name = GetStringUTF16(IDS_CROFFICE_FILTER_COLUMN) + u" " +
                base::ASCIIToUTF16(CellAddress{filter.range.first.row, column}.Name());
    for (const auto& key : filter.sort_keys) {
      if (key.index != column) continue;
      SetImageModel(STATE_NORMAL, ui::ImageModel::FromVectorIcon(
          key.descending ? vector_icons::kKeyboardArrowDownIcon : vector_icons::kKeyboardArrowUpIcon,
          active ? ui::kColorSysPrimary : ui::kColorIcon, 14));
      sort_description_ = GetStringUTF16(key.descending ? IDS_CROFFICE_SORT_DESCENDING : IDS_CROFFICE_SORT_ASCENDING) +
                          u" " + base::FormatNumber(key.priority);
      name += u" · " + sort_description_;
      break;
    }
    SetTooltipText(name);
    GetViewAccessibility().SetName(name);
    GetViewAccessibility().SetHasPopup(ax::mojom::HasPopup::kMenu);
    SetEnabled(document.worksheet_styles[sheet].allow_filters);
  }
 private:
  void Open(const ui::Event& event) {
    if (runner_ && runner_->IsRunning()) return;
    runner_.reset();
    menu_.Clear();
    values_.clear();
    if (!sort_description_.empty()) menu_.AddTitle(sort_description_);
    menu_.AddItem(1, GetStringUTF16(IDS_CROFFICE_CLEAR_FILTER));
    CellRange data{{filter_->range.first.row + 1, column_}, {filter_->range.last.row, column_}};
    std::map<std::u16string, std::u16string> choices;
    const auto& styles = document_->worksheet_styles[sheet_];
    auto eligible = [&](int row) {
      if (!styles.RowHidden(row)) return true;
      if (styles.manual_filter_rows.contains(row)) return false;
      const auto it = styles.sole_filter.find(row);
      return it != styles.sole_filter.end() && it->second.second == column_ &&
             &styles.filters[it->second.first] == &*filter_;
    };
    int next_row = data.first.row;
    auto add_missing = [&](int end) {
      while (next_row < end && !choices.contains(u"")) {
        if (eligible(next_row++)) choices.try_emplace(u"", u"");
      }
    };
    if (data.first.row <= data.last.row) {
      bool complete = document_->VisitSheetCells(sheet_, data, [&](const Block& cell) {
        add_missing(cell.row);
        next_row = cell.row + 1;
        if (choices.size() >= 10000) return false;
        if (!eligible(cell.row)) return true;
        auto value = document_->FilterValue(cell);
        auto key = base::i18n::FoldCase(value);
        choices.try_emplace(std::move(key), std::move(value));
        return choices.size() < 10000;
      });
      if (complete) add_missing(data.last.row + 1);
    }
    for (auto& entry : choices) {
      values_.push_back(std::move(entry.second));
      menu_.AddCheckItem(values_.size() + 1, values_.back().empty() ? GetStringUTF16(IDS_CROFFICE_FILTER_BLANKS) : values_.back());
    }
    runner_ = std::make_unique<views::MenuRunner>(&menu_, views::MenuRunner::COMBOBOX);
    runner_->RunMenuAt(GetWidget(), button_controller(), GetBoundsInScreen(), views::MenuAnchorPosition::kTopLeft,
                       ui::GetMenuSourceTypeForEvent(event));
  }
  bool IsCommandIdEnabled(int command) const override { return command != 1 || filter_->criteria.contains(column_); }
  bool IsCommandIdChecked(int command) const override {
    auto it = filter_->criteria.find(column_);
    if (command < 2 || it == filter_->criteria.end() || it->second.kind != AutoFilterColumn::kValues) return false;
    const auto& value = values_.at(command - 2);
    return value.empty() ? it->second.blanks : it->second.values.contains(base::i18n::FoldCase(value));
  }
  void ExecuteCommand(int command, int) override {
    apply_.Run({sheet_, {filter_->range.first.row, column_}, command == 1 ? std::nullopt : std::optional(values_.at(command - 2))});
  }
  const raw_ref<const OfficeDocument> document_;
  const size_t sheet_;
  const raw_ref<const WorksheetStyles::Filter> filter_;
  const int column_;
  std::u16string sort_description_;
  Apply apply_;
  std::vector<std::u16string> values_;
  ui::SimpleMenuModel menu_{this};
  std::unique_ptr<views::MenuRunner> runner_;
};
BEGIN_METADATA(SheetFilterButton)
END_METADATA

// The axis has zero width for a vertical stroke and zero height for a horizontal one.
void PaintCellEdge(gfx::Canvas* canvas, const gfx::Rect& axis, const CellBorder& edge) {
  if (edge.kind == CellBorder::kAbsent || edge.kind == CellBorder::kNil) return;
  const bool horizontal = axis.width() != 0;
  float width = std::max(.5f, edge.eighth_points / 6.f);
  const int strokes = edge.kind == CellBorder::kDouble ? 2 : edge.kind == CellBorder::kTriple ? 3 : 1;
  if (strokes > 1) width = std::max(1.f, width / (2 * strokes - 1));
  cc::PaintFlags flags;
  flags.setAntiAlias(true);
  flags.setColor(SK_ColorBLACK | edge.rgb);
  flags.setStrokeWidth(width);
  auto dash = SlideGeometry::Dash::kSolid;
  if (edge.kind == CellBorder::kDotted) dash = SlideGeometry::Dash::kDot;
  if (edge.kind == CellBorder::kDashed) dash = SlideGeometry::Dash::kDash;
  if (edge.kind == CellBorder::kDotDash) dash = SlideGeometry::Dash::kDashDot;
  if (edge.kind == CellBorder::kDotDotDash) dash = SlideGeometry::Dash::kSystemDashDotDot;
  ApplyLineDash(flags, {dash, {}}, width);
  for (int n = 0; n < strokes; ++n) {
    float offset = (2 * n - strokes + 1) * width;
    float dx = horizontal ? 0 : offset, dy = horizontal ? offset : 0;
    canvas->sk_canvas()->drawLine(axis.x() + dx, axis.y() + dy, axis.right() + dx, axis.bottom() + dy, flags);
  }
}

class SheetCellBorder : public views::Border {
 public:
  SheetCellBorder(const CellEdges& edges, gfx::Insets padding) : edges_(edges), padding_(padding) {}
  gfx::Insets GetInsets() const override {
    return padding_ + gfx::Insets::TLBR(Width(2), Width(0), Width(3), Width(1));
  }
  gfx::Size GetMinimumSize() const override { return {}; }
  void Paint(const views::View& view, gfx::Canvas* canvas) override {
    PaintBounds(canvas, view.GetLocalBounds());
  }
  void PaintBounds(gfx::Canvas* canvas, gfx::Rect rect) const {
    const std::array axes{gfx::Rect(rect.x() + Width(0) / 2, rect.y(), 0, rect.height()),
        gfx::Rect(rect.right() - (Width(1) + 1) / 2, rect.y(), 0, rect.height()),
        gfx::Rect(rect.x(), rect.y() + Width(2) / 2, rect.width(), 0),
        gfx::Rect(rect.x(), rect.bottom() - (Width(3) + 1) / 2, rect.width(), 0)};
    for (size_t i = 0; i < axes.size(); ++i) PaintCellEdge(canvas, axes[i], edges_[i]);
  }
 private:
  int Width(size_t i) const { return std::max(1, (edges_[i].eighth_points + 5) / 6); }
  CellEdges edges_;
  gfx::Insets padding_;
};

class TableGridView : public views::View {
  METADATA_HEADER(TableGridView, views::View)
 public:
  explicit TableGridView(const WordBorderLines& lines) {
    using Axis = std::tuple<int, uint64_t, bool, int>;
    struct Event { int at; bool start; size_t index; };
    std::map<Axis, std::vector<Event>> axes;
    for (size_t i = 0; i < lines.size(); ++i) {
      const auto& [rect, border] = lines[i];
      bool vertical = !rect.width();
      auto& events = axes[{border.table, border.inserted_table, vertical, vertical ? rect.x() : rect.y()}];
      events.push_back({vertical ? rect.y() : rect.x(), true, i});
      events.push_back({vertical ? rect.bottom() : rect.right(), false, i});
    }
    auto rank = [&](size_t index) {
      const auto& e = lines[index].second.edge;
      constexpr std::array weights{0, 1, 2, 3, 0, 0, 8, 9, 10, 0};
      const int r = SkColorGetR(e.rgb), g = SkColorGetG(e.rgb), b = SkColorGetB(e.rgb);
      return std::tuple(e.kind == CellBorder::kNil, std::max(1, weights[e.kind] * e.eighth_points),
                        -static_cast<int>(e.kind), -(r + 2 * g + b), -(2 * g + b), -g, SIZE_MAX - index);
    };
    auto less = [&](size_t a, size_t b) { return rank(a) < rank(b); };
    gfx::Rect bounds;
    for (auto& [axis, events] : axes) {
      auto [table, inserted, vertical, coordinate] = axis;
      std::ranges::sort(events, {}, &Event::at);
      std::set<size_t, decltype(less)> active(less);
      int previous = events.front().at;
      for (const auto& event : events) {
        if (previous < event.at && !active.empty()) {
          const auto& edge = lines[*active.rbegin()].second.edge;
          if (edge.kind != CellBorder::kNil) {
            gfx::Rect segment = vertical ? gfx::Rect(coordinate, previous, 0, event.at - previous) :
                                           gfx::Rect(previous, coordinate, event.at - previous, 0);
            strokes_.emplace_back(segment, edge);
            segment.Outset(std::max(2, edge.eighth_points / 6 + 1));
            bounds.Union(segment);
          }
        }
        if (event.start) active.insert(event.index);
        else active.erase(event.index);
        previous = event.at;
      }
    }
    SetBoundsRect(bounds);
    for (auto& stroke : strokes_) stroke.first.Offset(-bounds.x(), -bounds.y());
    SetCanProcessEventsWithinSubtree(false);
    SetPaintToLayer();
    layer()->SetFillsBoundsOpaquely(false);
  }
  void OnPaint(gfx::Canvas* canvas) override {
    for (const auto& [line, edge] : strokes_) PaintCellEdge(canvas, line, edge);
  }
 private:
  std::vector<std::pair<gfx::Rect, CellBorder>> strokes_;
};
BEGIN_METADATA(TableGridView)
END_METADATA

class SlideActionButton : public views::Button {
  METADATA_HEADER(SlideActionButton, views::Button)
 public:
  SlideActionButton(const SlideAction& action, base::RepeatingClosure follow)
      : views::Button(std::move(follow)) {
    SetMirrored(false);
    SetUseDefaultFillLayout(false);
    SetFocusBehavior(FocusBehavior::ALWAYS);
    GetViewAccessibility().SetRole(ax::mojom::Role::kLink);
    if (!action.tooltip.empty()) SetTooltipText(action.tooltip);
    GetViewAccessibility().SetName(action.name.empty() ? GetStringUTF16(IDS_CROFFICE_SLIDE) : action.name);
  }
  ui::Cursor GetCursor(const ui::MouseEvent&) override { return ui::mojom::CursorType::kHand; }
};
BEGIN_METADATA(SlideActionButton)
END_METADATA

class SlidePageBackground : public views::Background {
 public:
  explicit SlidePageBackground(const SlideBackground& fill) : base_(fill.base_color), brush_(fill.gradient) {}
  void Paint(gfx::Canvas* canvas, views::View* view) const override {
    auto bounds = view->GetLocalBounds();
    canvas->FillRect(bounds, base_);
    if (auto shader = brush_.Shader(bounds.width(), bounds.height())) {
      cc::PaintFlags flags;
      flags.setShader(std::move(shader));
      canvas->DrawRect(bounds, flags);
    }
  }
 private:
  SkColor base_;
  SlideGradientBrush brush_;
};

class PositionedTabLeader : public views::Background {
 public:
  PositionedTabLeader(ParagraphFormat::TabStop::Leader leader, gfx::FontList font, SkColor color)
      : leader_(leader), font_(std::move(font)), color_(color) {}
  void Paint(gfx::Canvas* canvas, views::View* view) const override {
    DrawWordTabLeader(*canvas, leader_, 0, view->width(), font_.GetBaseline(), font_.GetFontSize(), color_);
  }
 private:
  ParagraphFormat::TabStop::Leader leader_;
  gfx::FontList font_;
  SkColor color_;
};

class WordPageView : public views::View {
  METADATA_HEADER(WordPageView, views::View)
 public:
  WordPageView(const OfficeDocument& doc, base::RepeatingCallback<void(const std::string&)> follow,
               base::RepeatingClosure field_result_focused,
               const BlockPage& page)
      : document_(doc), follow_(std::move(follow)), field_result_focused_(std::move(field_result_focused)),
        cell_fills_(page.cell_fills), section_(page.section), page_number_(page.number.value),
        crop_marks_subscription_(OnOfficeCropMarksChanged(
            base::BindRepeating(&WordPageView::SchedulePaint, base::Unretained(this)))) {
    SetMirrored(false);
    const auto& page_section = doc.word_sections[page.section];
    body_margins_ = gfx::Insets::TLBR(page.body_top, page_section.LeftMargin(page_number_),
                                    page.body_bottom, page_section.RightMargin(page_number_));
    const auto& border = page_section.page_borders;
    if (border && (page.first_in_section ? border->first_page : border->other_pages)) {
      border_bounds_ = gfx::Rect(page_section.paper_width, page_section.paper_height);
      const auto& gap = border->space;
      if (border->from_page) {
        border_bounds_.Inset(gfx::Insets::TLBR(gap[2], gap[0], gap[3], gap[1]));
      } else {
        auto outset = [&](size_t i) { return gap[i] + (border->edges[i].eighth_points + 5) / 6; };
        const int top = page.header_height && border->surround_header
                            ? std::min(page.body_top, page_section.header_distance) : page.body_top;
        const int bottom = page.footer_height && border->surround_footer
                               ? std::min(page.body_bottom, page_section.footer_distance) : page.body_bottom;
        border_bounds_.Inset(gfx::Insets::TLBR(top - outset(2),
            page_section.LeftMargin(page_number_) - outset(0), bottom - outset(3),
            page_section.RightMargin(page_number_) - outset(1)));
      }
    }
    for (const auto& label : page.line_numbers) {
      const auto& piece = page.pieces[label.piece];
      line_numbers_.emplace_back(label.right, piece.bounds.y() + label.top, label.number);
    }
    // Continuous sections can occupy different vertical bands on a single page.
    std::map<size_t, std::pair<int, int>> bands;
    for (const auto& piece : page.pieces) {
      const auto& block = doc.blocks[piece.block];
      if (block.floating_text) continue;
      auto [it, added] = bands.try_emplace(block.section, piece.bounds.y(), piece.bounds.bottom());
      if (!added) {
        it->second.first = std::min(it->second.first, piece.bounds.y());
        it->second.second = std::max(it->second.second, piece.bounds.bottom());
      }
    }
    for (const auto& [index, band] : bands) {
      const auto& section = doc.word_sections[index];
      if (!section.column_separator) continue;
      const int offset = section.LeftMargin(page.number.value) - section.margin_left;
      for (int col = 1; col < section.ColumnCount(); ++col) {
        auto a = section.ColumnBounds(col - 1), b = section.ColumnBounds(col);
        if (b.x() < a.x()) std::swap(a, b);
        column_rules_.emplace_back(offset + (a.right() + b.x()) / 2, band.first, 1, band.second - band.first);
      }
    }
  }
  PageText* AddPageText(views::View* host, const Block& block, const WordPageNumber& page,
                        std::optional<size_t> count, const std::map<std::string, WordBookmarkReference>& references) {
    TrackPageFields(block);
    return host->AddChildView(std::make_unique<PageText>(*document_, block, page, count, references, follow_, field_result_focused_));
  }

  void TrackPageFields(const Block& block) {
    if (!has_page_fields_)
      has_page_fields_ = std::ranges::any_of(block.runs, [](const Run& run) { return !run.field_code.empty(); });
  }
  bool has_page_fields() const { return has_page_fields_; }

  void AddArtwork(const Block& block, gfx::Rect paragraph) {
    for (const auto& polygon : block.polygons) {
      const auto offset = polygon.anchor.Offset(document_->word_sections[block.section], paragraph, page_number_);
      if (!polygon.path.isEmpty()) {
        auto path = polygon.path.makeOffset(offset.x(), offset.y());
        if (polygon.color) artwork_.push_back({path, polygon.color, 0});
        if (polygon.stroke) {
          artwork_.push_back({path, *polygon.stroke, polygon.stroke_width});
          if (!polygon.line_ends.isEmpty()) artwork_.push_back({polygon.line_ends.makeOffset(offset.x(), offset.y()), *polygon.stroke, 0});
        }
        continue;
      }
      SkPathBuilder path;
      path.moveTo(polygon.points.front().x() + offset.x(), polygon.points.front().y() + offset.y());
      for (size_t i = 1; i < polygon.points.size(); ++i)
        path.lineTo(polygon.points[i].x() + offset.x(), polygon.points[i].y() + offset.y());
      path.close();
      artwork_.push_back({path.detach(), polygon.color, 0});
    }
  }

  void OnPaint(gfx::Canvas* canvas) override {
    views::View::OnPaint(canvas);
    const auto& border = document_->word_sections[section_].page_borders;
    if (border && !border_bounds_.IsEmpty() && border->behind_text)
      SheetCellBorder(border->edges, gfx::Insets()).PaintBounds(canvas, border_bounds_);
    if (ShowOfficeCropMarks()) PaintCropMarks(canvas);
    for (const auto& [right, y, number] : line_numbers_) {
      const auto& font = views::Textfield::GetDefaultFontList();
      canvas->DrawStringRectWithFlags(base::NumberToString16(number), font, SK_ColorBLACK,
          gfx::Rect(0, y, std::max(0, right), font.GetHeight()), gfx::Canvas::TEXT_ALIGN_RIGHT | gfx::Canvas::NO_ELLIPSIS);
    }
    for (const auto& line : column_rules_) canvas->FillRect(line, SK_ColorBLACK);
    for (const auto& [bounds, fill] : cell_fills_)
      PaintWordShading(*canvas, GetMirroredRect(bounds), fill.shading);
    cc::PaintFlags paint;
    paint.setAntiAlias(true);
    for (const auto& [path, color, width] : artwork_) {
      paint.setStyle(width ? cc::PaintFlags::kStroke_Style : cc::PaintFlags::kFill_Style);
      paint.setStrokeWidth(width);
      paint.setColor(color);
      canvas->DrawPath(path, paint);
    }
  }

  void ScrollRectToVisible(const gfx::Rect& rect) override {
    // Restoring keyboard focus on window activation must preserve the reading position.
    auto* focus = GetFocusManager();
    if (focus && focus->IsSettingFocusedView() &&
        focus->focus_change_reason() == views::FocusManager::FocusChangeReason::kFocusRestore &&
        Contains(focus->GetFocusedView())) return;
    // Descendants report caret and focus rectangles in unscaled page units.
    if (parent()) parent()->ScrollRectToVisible(ConvertRectToParent(rect));
  }
  void AddFrontPageBorder() {
    const auto& border = document_->word_sections[section_].page_borders;
    if (!border || border_bounds_.IsEmpty() || border->behind_text) return;
    auto* view = AddChildView(std::make_unique<views::View>());
    view->SetCanProcessEventsWithinSubtree(false);
    view->GetViewAccessibility().SetIsIgnored(true);
    view->SetBorder(std::make_unique<SheetCellBorder>(border->edges, gfx::Insets()));
    view->SetBoundsRect(border_bounds_);
    view->SetPaintToLayer();
    view->layer()->SetFillsBoundsOpaquely(false);
  }

 private:
  gfx::Rect border_bounds_;
  gfx::Insets body_margins_;
  std::vector<gfx::Rect> column_rules_;
  std::vector<std::tuple<int, int, int64_t>> line_numbers_;
  void PaintCropMarks(gfx::Canvas* canvas) const {
    gfx::Rect body = GetLocalBounds();
    body.Inset(body_margins_);
    if (body.IsEmpty()) return;
    body = GetMirroredRect(body);
    constexpr int kArm = 16;
    constexpr SkColor kMarkColor = SkColorSetRGB(0xbc, 0xbc, 0xbc);
    // The two strokes meet just outside each corner of the text area.
    // The page clips their outer ends when the margins are narrow.
    for (bool left : {true, false}) {
      int x = left ? body.x() - 1 : body.right();
      for (bool top : {true, false}) {
        int y = top ? body.y() - 1 : body.bottom();
        canvas->FillRect(gfx::Rect(left ? x - kArm + 1 : x, y, kArm, 1), kMarkColor);
        canvas->FillRect(gfx::Rect(x, top ? y - kArm + 1 : y, 1, kArm), kMarkColor);
      }
    }
  }

  const raw_ref<const OfficeDocument> document_;
  base::RepeatingCallback<void(const std::string&)> follow_;
  base::RepeatingClosure field_result_focused_;
  WordCellFills cell_fills_;
  bool has_page_fields_ = false;
  struct Artwork { SkPath path; SkColor color; float stroke_width; };
  std::vector<Artwork> artwork_;
  const size_t section_;
  const int64_t page_number_;
  base::CallbackListSubscription crop_marks_subscription_;
};

BEGIN_METADATA(WordPageView)
END_METADATA

class WorksheetAccessibleCell : public views::AXVirtualView {
 public:
  explicit WorksheetAccessibleCell(base::RepeatingClosure activate) : activate_(std::move(activate)) {
    SetRole(ax::mojom::Role::kGridCell);
    SetDefaultActionVerb(ax::mojom::DefaultActionVerb::kSelect);
    AddAction(ax::mojom::Action::kDoDefault);
    AddAction(ax::mojom::Action::kFocus);
  }
  bool HandleAccessibleAction(const ui::AXActionData& data) override {
    if (data.action != ax::mojom::Action::kDoDefault && data.action != ax::mojom::Action::kFocus)
      return AXVirtualView::HandleAccessibleAction(data);
    activate_.Run();
    return true;
  }
 private:
  base::RepeatingClosure activate_;
};

// Keep the spreadsheet's sparse address space out of the view tree. Only
// boundaries of visible cells need tracks, including both ends of a merge.
class WorksheetPane : public views::View {
  METADATA_HEADER(WorksheetPane, views::View)
 public:
  using Click = base::RepeatingCallback<void(gfx::Point)>;
  using Paint = base::RepeatingCallback<void(gfx::Canvas*)>;
  WorksheetPane(Click click, Paint paint) : click_(std::move(click)), paint_(std::move(paint)) {}
  bool OnMousePressed(const ui::MouseEvent& event) override {
    if (!event.IsOnlyLeftMouseButton()) return false;
    click_.Run(event.location());
    return true;
  }
  void OnGestureEvent(ui::GestureEvent* event) override {
    if (event->type() == ui::EventType::kGestureTap) {
      click_.Run(event->location());
      event->SetHandled();
    } else views::View::OnGestureEvent(event);
  }
  void OnPaintBackground(gfx::Canvas* canvas) override { paint_.Run(canvas); }
 private:
  Click click_;
  Paint paint_;
};

BEGIN_METADATA(WorksheetPane)
END_METADATA

class WorksheetOverlay : public views::View {
  METADATA_HEADER(WorksheetOverlay, views::View)
 public:
  explicit WorksheetOverlay(WorksheetPane::Paint paint) : paint_(std::move(paint)) {
    SetCanProcessEventsWithinSubtree(false);
    GetViewAccessibility().SetIsIgnored(true);
    SetPaintToLayer();
    layer()->SetFillsBoundsOpaquely(false);
  }
  void OnPaint(gfx::Canvas* canvas) override { paint_.Run(canvas); }
 private:
  WorksheetPane::Paint paint_;
};
BEGIN_METADATA(WorksheetOverlay)
END_METADATA

// The pane owns the drag so the pointer can leave the header while resizing.
class WorksheetHeaderPane : public views::View {
  METADATA_HEADER(WorksheetHeaderPane, views::View)
 public:
  using Hit = base::RepeatingCallback<std::optional<SheetTrack>(gfx::Point)>;
  using Drag = base::RepeatingCallback<void(SheetTrack, int, bool)>;
  WorksheetHeaderPane(Hit hit, Drag drag, base::RepeatingClosure cancel)
      : hit_(std::move(hit)), drag_(std::move(drag)), cancel_(std::move(cancel)) {}
  ui::Cursor GetCursor(const ui::MouseEvent& event) override {
    auto track = active_ ? active_ : hit_.Run(event.location());
    if (!track) return views::View::GetCursor(event);
    return track->axis == SheetAxis::kRow ? ui::mojom::CursorType::kRowResize : ui::mojom::CursorType::kColumnResize;
  }
  bool OnMousePressed(const ui::MouseEvent& event) override {
    if (!event.IsOnlyLeftMouseButton()) return false;
    active_ = hit_.Run(event.location());
    if (!active_) return false;
    start_ = Position(event);
    drag_.Run(*active_, 0, false);
    return true;
  }
  bool OnMouseDragged(const ui::MouseEvent& event) override {
    if (!active_) return false;
    drag_.Run(*active_, Position(event) - start_, false);
    return true;
  }
  void OnMouseReleased(const ui::MouseEvent& event) override {
    if (!active_) return;
    const int delta = Position(event) - start_;
    drag_.Run(*std::exchange(active_, std::nullopt), delta, true);
  }
  void OnMouseCaptureLost() override {
    active_.reset();
    cancel_.Run();
  }
 private:
  int Position(const ui::MouseEvent& event) const {
    return active_->axis == SheetAxis::kRow ? event.y() : event.x();
  }
  Hit hit_;
  Drag drag_;
  base::RepeatingClosure cancel_;
  std::optional<SheetTrack> active_;
  int start_ = 0;
};
BEGIN_METADATA(WorksheetHeaderPane)
END_METADATA

// Map worksheet track offsets to paper coordinates. Page breaks always precede
// a complete visible row or column. An oversized track gets a page of its own.
class SheetPageAxis {
 public:
  struct Page { int track, raw, origin, length, paper, title_raw, title; bool manual; bool between_areas = false; };
  template <typename Offset>
  static int Repeated(int track, std::pair<int, int> titles, Offset offset) {
    return track <= titles.first || titles.first == titles.second ? 0 :
        offset(std::min(track, titles.second)) - offset(titles.first);
  }
  template <typename Visit>
  void VisitPrinted(int first, int last, Visit visit) const {
    auto it = std::ranges::upper_bound(pages_, first, {}, &Page::origin);
    if (it != pages_.begin()) --it;
    for (; it != pages_.end() && it->origin < last; ++it) {
      const int index = static_cast<int>(it - pages_.begin()) - first_printed_;
      if (index >= 0 && index < printed_) visit(*it, index);
    }
  }
  int count() const { return printed_; }
  int PrintEnd() const { return pages_.empty() ? 0 : pages_.back().raw; }
  // Page layout is an editable grid with one coordinate per row/column.
  // A full-width gutter is possible only when it cuts no other printed page.
  using PageSpans = std::map<int, std::pair<int, int>>;
  void AddPageSpans(PageSpans& spans) const {
    for (size_t i = 1; i < pages_.size(); ++i) {
      ++spans[pages_[i - 1].track].first;
      ++spans[pages_[i].track].second;
    }
  }
  static std::map<int, int> SharedBands(const PageSpans& spans) {
    std::map<int, int> bands;
    int open = 0, first = 0;
    for (const auto& [track, counts] : spans) {
      open -= counts.second;
      if (!open) {
        if (counts.second) bands.emplace(first, track);
        first = track;
      }
      open += counts.first;
    }
    return bands;
  }
  int margin() const { return margin_; }
  template <typename Offset, typename TrackAt>
  void Build(int first, int end, int paper, int before, int after, int print_first, int print_end,
             std::pair<int, int> titles, const std::set<int>& manual, bool preview, Offset offset, TrackAt track_at,
             const std::map<int, int>& shared_bands = {}) {
    preview_ = preview;
    margin_ = before;
    int origin = kGap;
    for (int track = preview ? print_first : first; track < (preview ? print_end : end);) {
      const int raw = offset(track);
      const bool printed = track >= print_first && track < print_end;
      if (track == print_first) first_printed_ = pages_.size();
      if (printed) ++printed_;
      int title = printed ? Repeated(track, titles, offset) : 0;
      int next = std::clamp(track_at(base::ClampAdd(raw, std::max(1, paper - before - after - title))), track + 1, end);
      if (auto brk = manual.upper_bound(track); brk != manual.end()) next = std::min(next, *brk);
      if (track < print_first) next = std::min(next, print_first);
      else if (track < print_end) next = std::min(next, print_end);
      bool between_areas = false;
      if (auto band = shared_bands.lower_bound(track); band != shared_bands.end()) {
        if (track == band->first) next = band->second;
        else if (printed) {
          // Keep intervening cells reachable without creating an extra sheet
          // of paper for columns or rows outside every print area.
          between_areas = true;
          next = band->first;
          title = 0;
        } else next = std::min(next, band->first);
      }
      const int length = offset(next) - raw;
      pages_.push_back({track, raw, preview ? raw : origin, length,
                        between_areas ? length : std::max<int>(paper, base::ClampAdd(length, base::ClampAdd(title, before + after))),
                        title ? offset(titles.first) : 0, title, track == print_first || manual.contains(track), between_areas});
      origin = base::ClampAdd(origin, base::ClampAdd(pages_.back().paper, kGap));
      if (!preview && origin >= INT_MAX - 32768) break;
      track = next;
    }
    if (preview) pages_.push_back({print_end, offset(print_end), offset(print_end), 0, 0, 0, 0, true});
  }
  template <typename Paint>
  void BreakLines(int first, int end, Paint paint) const {
    auto it = std::ranges::lower_bound(pages_, first, {}, &Page::raw);
    for (; it != pages_.end() && it->raw <= end; ++it) paint(it->raw, it->manual);
  }
  int Offset(int track, int raw) const {
    if (preview_ || pages_.empty()) return raw;
    auto it = std::ranges::upper_bound(pages_, track, {}, &Page::track);
    if (it == pages_.begin()) return 0;
    const auto& page = *std::prev(it);
    return std::min<int>(INT_MAX - 32768, base::ClampAdd(page.origin, base::ClampAdd((page.between_areas ? 0 : margin_) + page.title, raw - page.raw)));
  }
  int Raw(int pixel) const {
    if (preview_ || pages_.empty()) return pixel;
    auto it = std::ranges::upper_bound(pages_, pixel, {}, &Page::origin);
    if (it == pages_.begin()) return 0;
    const auto& page = *std::prev(it);
    return page.raw + std::clamp(pixel - page.origin - (page.between_areas ? 0 : margin_) - page.title, 0, page.length);
  }
  template <typename Paint>
  void PaintMargins(int first, int last, bool gutters, Paint paint) const {
    if (pages_.empty()) return;
    auto it = std::ranges::upper_bound(pages_, first, {}, &Page::origin);
    if (it != pages_.begin()) --it;
    if (gutters && first < kGap) paint(0, kGap);
    for (; it != pages_.end() && it->origin < last; ++it) {
      const int edge = base::ClampAdd(it->origin, it->paper);
      if (gutters) paint(edge, kGap);
      else if (!it->between_areas) {
        paint(it->origin, margin_);
        const int end = base::ClampAdd(it->origin, margin_ + it->title + it->length);
        paint(end, edge - end);
      }
    }
  }
 private:
  int printed_ = 0, first_printed_ = 0;
  bool preview_ = false;
  static constexpr int kGap = 12;
  int margin_ = 0;
  std::vector<Page> pages_;
};

class WorksheetDrawingView : public views::Button {
  METADATA_HEADER(WorksheetDrawingView, views::Button)
 public:
  WorksheetDrawingView(const OfficeDocument& doc, const SheetDrawing& drawing, gfx::Size size, PictureLoader& loader, base::RepeatingClosure follow)
      : views::Button(std::move(follow)), drawing_(drawing) {
    const bool linked = drawing.destination || !drawing.external.empty();
    SetCanProcessEventsWithinSubtree(linked);
    SetFocusBehavior(linked ? FocusBehavior::ALWAYS : FocusBehavior::NEVER);
    SetMirrored(false);
    SetPaintToLayer();
    layer()->SetFillsBoundsOpaquely(false);
    GetViewAccessibility().SetRole(linked ? ax::mojom::Role::kLink : ax::mojom::Role::kImage);
    std::u16string label;
    for (const auto& run : drawing.runs) label += run.text;
    GetViewAccessibility().SetName(label.empty() ? drawing.picture.description : label);
    if (drawing.picture.chart) {
      RefreshChart(doc);
    } else if (!drawing.picture.part.empty()) {
      auto picture = drawing.picture;
      picture.size = size;
      image_ = std::make_unique<OfficePicturePainter>(picture, loader, "", std::nullopt,
          base::BindRepeating(&WorksheetDrawingView::SchedulePaint, base::Unretained(this)));
    } else {
      text_ = gfx::RenderText::CreateRenderText();
      text_->SetCursorEnabled(false);
      text_->SetMultiline(true);
      text_->SetSoftWrap(drawing.wrap_text);
      text_->SetText(label);
      text_->SetColor(SK_ColorBLACK);
      text_->SetHorizontalAlignment(drawing.alignment == "ctr" ? gfx::ALIGN_CENTER :
                                    drawing.alignment == "r" ? gfx::ALIGN_RIGHT : gfx::ALIGN_LEFT);
      text_->SetVerticalAlignment(drawing.vertical == "ctr" ? gfx::ALIGN_MIDDLE :
                                  drawing.vertical == "b" ? gfx::ALIGN_BOTTOM : gfx::ALIGN_TOP);
      size_t offset = 0;
      for (const auto& run : drawing.runs) {
        gfx::Range range(offset, offset + run.text.size());
        offset = range.end();
        if (range.is_empty()) continue;
        if (run.rgb) text_->ApplyColor(*run.rgb, range);
        if (run.size) text_->ApplyFontSizeOverride(run.size, range);
        if (!run.family.empty()) text_->ApplyFontFamily(run.family, range);
        if (run.bold) text_->ApplyWeight(gfx::Font::Weight::BOLD, range);
        if (run.italic) text_->ApplyStyle(gfx::TEXT_STYLE_ITALIC, true, range);
        if (run.sheet_underline.value_or(false)) text_->ApplyStyle(gfx::TEXT_STYLE_UNDERLINE, true, range);
      }
    }
  }
  void RefreshChart(const OfficeDocument& doc) {
    if (!drawing_->picture.chart) return;
    auto revision = std::pair(doc.revision(), doc.calculation_generation());
    if (chart_ && chart_revision_ == revision) return;
    chart_ = doc.ResolveSheetChart(*drawing_->picture.chart);
    chart_revision_ = revision;
    SchedulePaint();
  }
  void PaintButtonContents(gfx::Canvas* canvas) override {
    if (chart_) { PaintOfficeChart(*canvas, *chart_, GetLocalBounds()); return; }
    if (image_) { image_->Paint(canvas, size()); return; }
    SkRect rect = gfx::RectToSkRect(GetLocalBounds());
    const float radius = drawing_->rounded ? std::min(width(), height()) / 6.f : 0;
    cc::PaintFlags flags;
    flags.setAntiAlias(true);
    if (drawing_->fill) {
      flags.setColor(*drawing_->fill);
      canvas->sk_canvas()->drawRoundRect(rect, radius, radius, flags);
    }
    if (drawing_->fill && !drawing_->bevel.IsEmpty()) {
      const float inset = std::min({float(drawing_->bevel.width()), width() / 2.f, height() / 2.f});
      const float depth = std::min(float(drawing_->bevel.height()), inset);
      const float strength = depth / std::max(1.f, inset);
      SkPoint axis[] = {{0, 0}, {inset, float(height())}};
      SkColor4f colors[] = {SkColor4f{1, 1, 1, .75f * strength}, SkColor4f{0, 0, 0, .5f * strength}};
      flags.setColor(SK_ColorWHITE);
      flags.setShader(cc::PaintShader::MakeLinearGradient(axis, colors, nullptr, 2, SkTileMode::kClamp));
      canvas->sk_canvas()->drawRoundRect(rect, radius, radius, flags);
      flags.setShader(nullptr);
      flags.setColor(*drawing_->fill);
      auto face = rect.makeInset(inset, depth);
      if (!face.isEmpty()) canvas->sk_canvas()->drawRoundRect(face, std::max(0.f, radius - depth), std::max(0.f, radius - depth), flags);
    }
    if (drawing_->stroke) {
      flags.setStyle(cc::PaintFlags::kStroke_Style);
      flags.setStrokeWidth(drawing_->stroke_width);
      flags.setColor(*drawing_->stroke);
      canvas->sk_canvas()->drawRoundRect(rect, radius, radius, flags);
    }
    gfx::Rect box = GetLocalBounds();
    box.Inset(drawing_->insets);
    text_->SetDisplayRect(box);
    if (drawing_->overflow_text) {
      const int extra = std::max(0, text_->GetStringSize().height() - box.height());
      if (drawing_->vertical == "ctr") box.Offset(0, -extra / 2);
      else if (drawing_->vertical == "b") box.Offset(0, -extra);
      box.set_height(box.height() + extra);
      text_->SetDisplayRect(box);
    }
    text_->Draw(canvas);
  }
 private:
  const raw_ref<const SheetDrawing> drawing_;
  std::optional<OfficeChart> chart_;
  std::pair<uint64_t, uint64_t> chart_revision_;
  std::unique_ptr<gfx::RenderText> text_;
  std::unique_ptr<OfficePicturePainter> image_;
};
BEGIN_METADATA(WorksheetDrawingView)
END_METADATA

class WorksheetGrid : public views::View, public ui::CompositorAnimationObserver {
  METADATA_HEADER(WorksheetGrid, views::View)
 public:
  using Attach = base::RepeatingCallback<void(views::View*, size_t)>;
  using Release = base::RepeatingCallback<bool(size_t)>;
  using Resize = base::RepeatingCallback<void(SheetTrack, double)>;
  using DrawingLink = base::RepeatingCallback<void(size_t, CellAddress)>;
  WorksheetGrid(PictureLoader& loader, DrawingLink link, views::ScrollView& scroll, OfficeDocument& doc, const BlockPage& page, Attach attach, Release release,
                base::RepeatingCallback<void(CellAddress, bool)> open, Resize resize, SheetFilterButton::Apply filter)
      : loader_(loader), drawing_link_(std::move(link)), scroll_(scroll), scroll_sync_(scroll.EnableScrollSynchronization()),
        document_(doc), section_(page.section), attach_(std::move(attach)), release_(std::move(release)), open_(std::move(open)), resize_(std::move(resize)), filter_(std::move(filter)) {
    SetMirrored(false);
    SetUseDefaultFillLayout(false);
    const auto& styles = doc.worksheet_styles[page.section];
    if (!styles.notes.empty()) SetFocusBehavior(FocusBehavior::ALWAYS);
    header_width_ = styles.show_headings ? 64 : 0;
    header_height_ = styles.show_headings ? 22 : 0;
    gfx::FontList font(gfx::Font(doc.normal_font, base::ClampRound(doc.normal_font_points * 4 / 3)));
    int digit = 1;
    for (char16_t ch = u'0'; ch <= u'9'; ++ch)
      digit = std::max(digit, gfx::GetStringWidth(std::u16string_view(&ch, 1), font));
    digit_width_ = digit;
    columns_.push_back(0);
    if (std::ranges::any_of(styles.drawings, [](const SheetDrawing& d) { return d.two_cell && d.fixed_size; }))
      original_columns_.push_back(0);
    for (int c = 0; c < 16384; ++c) {
      auto range = styles.column_widths.lower_bound(c);
      double width = range != styles.column_widths.end() && range->second.first <= c ?
                     range->second.second : styles.default_column_width.value_or(styles.base_column_width + 5.0 / digit);
      auto hidden = styles.hidden_columns.lower_bound(c);
      auto pixels = [&](double value) {
        return hidden != styles.hidden_columns.end() && hidden->second <= c ? 0 :
               static_cast<int>((256 * value + (128 / digit)) * digit / 256);
      };
      if (!original_columns_.empty()) original_columns_.push_back(base::ClampAdd(original_columns_.back(), pixels(width)));
      if (auto it = styles.auto_widths.find(c); it != styles.auto_widths.end()) width = it->second;
      if (auto it = styles.resized_columns.find(c); it != styles.resized_columns.end()) width = it->second;
      columns_.push_back(base::ClampAdd(columns_.back(), pixels(width)));
    }
    if (styles.view != WorksheetStyles::View::kNormal) {
      const auto& print = styles.print_page;
      bool preview = styles.view == WorksheetStyles::View::kPageBreakPreview;
      CellRange area{{1, 0}, styles.last_cell};
      for (const auto& merge : styles.merges) {
        area.last.row = std::max(area.last.row, merge.last.row);
        area.last.column = std::max(area.last.column, merge.last.column);
      }
      auto areas = print.areas;
      if (areas.empty()) areas.push_back(area);
      area = areas.front();
      for (const auto& region : areas) {
        area.first.column = std::min(area.first.column, region.first.column);
        area.last.column = std::max(area.last.column, region.last.column);
        area.first.row = std::min(area.first.row, region.first.row);
        area.last.row = std::max(area.last.row, region.last.row);
      }
      auto x_at = [&](int at) { return int(std::upper_bound(columns_.begin(), columns_.end(), at) - columns_.begin()) - 1; };
      auto y_at = [&](int at) { return styles.row_geometry.RowAtOffset(at); };
      auto x_offset = [&](int col) { return columns_[col]; };
      auto y_offset = [&](int row) { return styles.row_geometry.Offset(row); };
      int scale = print.scale;
      if (print.fit && (print.fit_width || print.fit_height)) {
        auto fits = [](int first, int end, int limit, int space, std::pair<int, int> titles, auto offset, auto at) {
          if (!limit) return true;
          for (int page = 0; page < limit && first < end; ++page) {
            const int remaining = space - SheetPageAxis::Repeated(first, titles, offset);
            if (offset(first + 1) - offset(first) > remaining) return false;
            first = std::max(first + 1, at(base::ClampAdd(offset(first), remaining)));
          }
          return first >= end;
        };
        int lo = 10, hi = 100;
        while (lo < hi) {
          int mid = (lo + hi + 1) / 2;
          auto extent = [&](int paper, int before, int after) {
            return base::ClampRound(100. * paper / mid) - base::ClampRound(100. * before / mid) - base::ClampRound(100. * after / mid);
          };
          bool all_fit = std::ranges::all_of(areas, [&](const CellRange& region) {
            return fits(region.first.column, region.last.column + 1, print.fit_width,
                        extent(print.paper.width(), print.margins.left(), print.margins.right()), print.titles.columns, x_offset, x_at) &&
                   fits(region.first.row, region.last.row + 1, print.fit_height,
                        extent(print.paper.height(), print.margins.top(), print.margins.bottom()), print.titles.rows, y_offset, y_at);
          });
          if (all_fit) lo = mid;
          else hi = mid - 1;
        }
        scale = lo;
      }
      auto scaled = [&](int n) { return base::ClampRound(n * 100. / scale); };
      print_scale_ = scale;
      auto build_x = [&](SheetPageAxis& axis, const CellRange& range, const std::set<int>& breaks, bool raw, const std::map<int, int>& bands = {}) {
        axis.Build(0, max_column_, scaled(print.paper.width()), scaled(print.margins.left()), scaled(print.margins.right()),
                   range.first.column, range.last.column + 1, print.titles.columns, breaks, raw, x_offset, x_at, bands);
      };
      auto build_y = [&](SheetPageAxis& axis, const CellRange& range, const std::set<int>& breaks, bool raw, const std::map<int, int>& bands = {}) {
        axis.Build(1, max_row_ + 1, scaled(print.paper.height()), scaled(print.margins.top()), scaled(print.margins.bottom()),
                   range.first.row, range.last.row + 1, print.titles.rows, breaks, raw, y_offset, y_at, bands);
      };
      SheetPageAxis::PageSpans column_spans, row_spans;
      for (const auto& range : areas) {
        auto& region = print_regions_.emplace_back();
        region.cells = range;
        build_x(region.x, range, print.column_breaks, true);
        build_y(region.y, range, print.row_breaks, true);
        region.bounds = {x_offset(range.first.column), y_offset(range.first.row),
                         x_offset(range.last.column + 1) - x_offset(range.first.column),
                         y_offset(range.last.row + 1) - y_offset(range.first.row)};
        region.first_page = print_count_;
        print_count_ += int64_t(region.x.count()) * region.y.count();
        if (!preview && areas.size() > 1) {
          region.x.AddPageSpans(column_spans);
          region.y.AddPageSpans(row_spans);
        }
      }
      if (!preview) {
        build_x(pages_x_, area, print.column_breaks, false, SheetPageAxis::SharedBands(column_spans));
        build_y(pages_y_, area, print.row_breaks, false, SheetPageAxis::SharedBands(row_spans));
      }
    }
    frozen_columns_ = styles.frozen_columns;
    frozen_rows_ = styles.frozen_rows;
    auto has_border = [&](size_t style) {
      return std::ranges::any_of(doc.cell_styles[style].edges, [](const CellBorder& edge) { return edge.kind != CellBorder::kAbsent; });
    };
    inherited_borders_ = has_border(0) || std::ranges::any_of(styles.rows, [&](const auto& row) { return has_border(row.second); }) ||
        std::ranges::any_of(styles.columns, [&](const auto& column) { return has_border(column.second.second); });
    for (int n = 0; n < 9; ++n) {
      auto* clip = AddChildView(std::make_unique<views::View>());
      clips_[n] = clip;
      clip->SetMirrored(false);
      clip->SetUseDefaultFillLayout(false);
      clip->SetPaintToLayer(ui::LAYER_NOT_DRAWN);
      clip->layer()->SetMasksToBounds(true);
      auto& pane = panes_[n];
      if (n % 3 && n / 3) {
        pane = clip->AddChildView(std::make_unique<WorksheetPane>(
            base::BindRepeating(&WorksheetGrid::ClickCell, base::Unretained(this), n),
            base::BindRepeating(&WorksheetGrid::PaintGrid, base::Unretained(this), n)));
        // Virtual children replace a view's accessible children. Give them a
        // separate owner so the native editor and list button remain accessible.
        accessible_[n] = pane->AddChildView(std::make_unique<views::View>());
        accessible_[n]->SetCanProcessEventsWithinSubtree(false);
        accessible_[n]->GetViewAccessibility().SetRole(ax::mojom::Role::kGroup);
        auto* outline = clip->AddChildView(std::make_unique<views::View>());
        outlines_[n] = outline;
        outline->SetCanProcessEventsWithinSubtree(false);
        outline->GetViewAccessibility().SetIsIgnored(true);
        outline->SetPaintToLayer();
        outline->layer()->SetFillsBoundsOpaquely(false);
        outline->SetVisible(false);
        range_overlays_[n] = clip->AddChildView(std::make_unique<WorksheetOverlay>(
            base::BindRepeating(&WorksheetGrid::PaintSelectionRanges, base::Unretained(this), n)));
        if (!styles.notes.empty())
          note_overlays_[n] = clip->AddChildView(std::make_unique<WorksheetOverlay>(
              base::BindRepeating(&WorksheetGrid::PaintNotes, base::Unretained(this), n)));
      } else if (n) {
        pane = clip->AddChildView(std::make_unique<WorksheetHeaderPane>(
            base::BindRepeating(&WorksheetGrid::HeaderBoundary, base::Unretained(this), n),
            base::BindRepeating(&WorksheetGrid::DragBoundary, base::Unretained(this)),
            base::BindRepeating(&WorksheetGrid::HideGuide, base::Unretained(this))));
      } else pane = clip->AddChildView(std::make_unique<views::View>());
      pane->SetMirrored(false);
      pane->SetUseDefaultFillLayout(false);
      pane->SetPaintToLayer();
      pane->layer()->SetFillsBoundsOpaquely(false);
    }
    guide_ = AddChildView(std::make_unique<views::View>());
    guide_->SetCanProcessEventsWithinSubtree(false);
    guide_->SetPaintToLayer();
    guide_->SetBackground(views::CreateSolidBackground(ui::kColorSysPrimary));
    guide_->SetVisible(false);
    IndexCells(page);
    SelectCell(styles.Anchor(styles.active_cell));
    if (styles.pane_origin || doc.opening_viewport) {
      const auto cell = styles.pane_origin.value_or(styles.active_cell);
      opening_offset_ = gfx::Point(std::max(0, ColumnOffset(cell.column) - ColumnOffset(frozen_columns_)),
                                   std::max(0, RowOffset(cell.row) - RowOffset(frozen_rows_ + 1)));
    }
  }

  // Cell editors hold references into the block vector. Drop them before an
  // insertion, while keeping the viewport and its compositor scroll layer alive.
  void RemoveCellEditors() {
    while (!cells_.empty()) {
      auto* host = cells_.begin()->second.get();
      cells_.erase(cells_.begin());
      host->parent()->RemoveChildViewT(host);
    }
  }

  void IndexCells(const BlockPage& page) {
    const auto& styles = document_->worksheet_styles[section_];
    entries_.clear();
    for (auto& band : bands_) band.clear();
    const auto previous_size = used_;
    used_ = {};
    auto include = [&](CellAddress cell) {
      used_.SetToMax(gfx::Size(header_width_ + ColumnEnd(cell.column + 1), header_height_ + RowOffset(cell.row + 1)));
    };
    include({std::max(1, frozen_rows_), std::max(0, frozen_columns_ - 1)});
    for (const auto& [addr, note] : styles.notes) {
      include(addr);
      if (note.visible && note.anchor) include({(*note.anchor)[6] + 1, (*note.anchor)[4]});
    }
    for (const auto& drawing : styles.drawings) {
      auto box = DrawingBounds(drawing);
      used_.SetToMax({box.right(), box.bottom()});
    }
    for (const auto& region : print_regions_) include(region.cells.last);
    include(styles.last_cell);
    include(styles.active_cell);
    if (styles.pane_origin) include(*styles.pane_origin);
    for (const auto& merge : styles.merges) include(merge.last);
    for (const auto& table : styles.tables) include(table.range.last);
    if (!styles.resized_rows.empty()) include({styles.resized_rows.rbegin()->first, 0});
    if (!styles.resized_columns.empty()) include({1, styles.resized_columns.rbegin()->first});
    for (size_t i = page.first; i < page.end; ++i) {
      const auto& block = document_->blocks[i];
      include({block.row, block.column});
      if (block.merge_covered || styles.Hidden({block.row, block.column})) continue;
      const int col = block.column, row = block.row;
      const int pane = CellPane({row, col});
      gfx::Rect box(header_width_ + ColumnOffset(col), header_height_ + RowOffset(row),
                    ColumnEnd(col + block.grid_span) - ColumnOffset(col),
                    RowEnd(std::max(row, block.merge_end_row) + 1) - RowOffset(row));
      if (box.IsEmpty()) continue;
      entries_.emplace(i, Entry{pane, box});
      auto& band = bands_[pane];
      band.push_back({i, std::max(box.bottom(), band.empty() ? 0 : band.back().bottom)});
    }
    if (previous_size != used_) PreferredSizeChanged();
  }

  void SelectCell(CellAddress address, bool user_selection = false) {
    if (!document_->CanSelectCell(section_, address)) return;
    selected_address_ = address;
    auto& styles = document_->worksheet_styles[section_];
    if (user_selection && (address != styles.active_cell || !styles.selected_ranges.empty())) {
      styles.selected_ranges.clear();
      styles.active_cell = address;
      styles.selection_changed = true;
    }
    auto last = address;
    for (const auto& merge : styles.merges) {
      if (merge.first == address) {
        last = merge.last;
        break;
      }
    }
    selection_ = gfx::Rect(header_width_ + ColumnOffset(address.column), header_height_ + RowOffset(address.row),
                           ColumnEnd(last.column + 1) - ColumnOffset(address.column),
                           RowEnd(last.row + 1) - RowOffset(address.row));
    UpdateSelection();
  }

  bool ShowNote(const ui::KeyEvent& key, views::View* anchor) {
    if (key.type() != ui::EventType::kKeyPressed || key.key_code() != ui::VKEY_F2 || !key.IsShiftDown() ||
        key.IsControlDown() || key.IsAltDown() || !selected_address_) return false;
    const auto& notes = document_->worksheet_styles[section_].notes;
    auto it = notes.find(*selected_address_);
    if (it == notes.end()) return false;
    if (anchor == this && outlines_[CellPane(*selected_address_)])
      anchor = outlines_[CellPane(*selected_address_)];
    ShowWordComments(anchor, std::make_shared<const WordCommentThread>(WordCommentThread{it->second.comment}));
    return true;
  }
  bool OnKeyPressed(const ui::KeyEvent& key) override {
    return ShowNote(key, this) || views::View::OnKeyPressed(key);
  }
  std::optional<CellAddress> selected_address() const { return selected_address_; }

  void ScrollRectToVisible(const gfx::Rect& rect) override {
    auto* focus = GetFocusManager();
    if (focus && focus->IsSettingFocusedView() && (rect.IsEmpty() || viewport_.Intersects(rect))) return;
    views::View::ScrollRectToVisible(rect);
  }

  bool SheetRTL() const { return document_->worksheet_styles[section_].right_to_left; }
  std::optional<gfx::Point> TakeOpeningOffset() { return std::exchange(opening_offset_, std::nullopt); }
  void StopTouchpad() {
    scroll_frames_.Reset();
    fling_.reset();
    pending_scroll_ = {};
    touchpad_active_ = false;
    remainder_x_ = remainder_y_ = 0;
  }
  bool ScrollTouchpad(const ui::ScrollEvent& event) {
    auto* compositor = GetWidget() ? GetWidget()->GetCompositor() : nullptr;
    if (!compositor) return false;
    const gfx::Vector2dF delta(SheetRTL() ? -event.x_offset() : event.x_offset(), event.y_offset());
    switch (event.type()) {
      case ui::EventType::kScroll:
        fling_.reset();
        touchpad_active_ = true;
        pending_scroll_ += delta;
        break;
      case ui::EventType::kScrollFlingStart: {
        if (!touchpad_active_) return false;
        touchpad_active_ = false;
        const auto viewport = scroll_->GetVisibleRect().size();
        if (!delta.IsZero() && !viewport.IsEmpty() && gfx::Animation::ScrollAnimationsEnabledBySystem() &&
            !gfx::Animation::PrefersReducedMotion()) {
          // Both the input velocity and viewport are in device-independent pixels.
          fling_.emplace(delta, event.time_stamp(), gfx::Vector2dF(96, 96), 1.f, viewport);
          fling_offset_ = {};
        }
        break;
      }
      case ui::EventType::kScrollFlingCancel:
        // Keep direct motion already received for the next frame.
        fling_.reset();
        touchpad_active_ = false;
        break;
      default:
        return false;
    }
    if (!scroll_frames_.IsObserving() && (fling_ || !pending_scroll_.IsZero()))
      scroll_frames_.Observe(compositor);
    return true;
  }
  gfx::Size MinimumScrollExtent(gfx::Size viewport) const {
    gfx::Size extent(base::ClampAdd(used_.width(), viewport.width()), base::ClampAdd(used_.height(), viewport.height()));
    extent.SetToMax(travel_);
    extent.SetToMin(WholeSheetSize());
    return extent;
  }
  void AllowScrollOrigin(gfx::Point origin, gfx::Size viewport) {
    gfx::Size next(base::ClampAdd(origin.x(), viewport.width()), base::ClampAdd(origin.y(), viewport.height()));
    next.SetToMin(WholeSheetSize());
    next.SetToMax(travel_);
    if (MinimumScrollExtent(viewport).width() >= next.width() &&
        MinimumScrollExtent(viewport).height() >= next.height()) return;
    travel_ = next;
    PreferredSizeChanged();
    scroll_->DeprecatedLayoutImmediately();
  }
  bool OnMouseWheel(const ui::MouseWheelEvent& event) override {
    const int dx = SheetRTL() ? -event.x_offset() : event.x_offset();
    ExtendAtEdge(dx, event.y_offset());
    if (SheetRTL() && dx) {
      scroll_->horizontal_scroll_bar()->OnMouseWheel(ui::MouseWheelEvent(event, dx, 0));
      if (event.y_offset()) scroll_->vertical_scroll_bar()->OnMouseWheel(ui::MouseWheelEvent(event, 0, event.y_offset()));
      return true;
    }
    return false;
  }
  bool ContainsCell(size_t index) const { return entries_.contains(index); }
  std::optional<CellAddress> AdjacentCell(size_t index, bool horizontal, bool backwards) const {
    auto it = entries_.find(index);
    if (it == entries_.end()) return {};
    const auto& box = it->second.box;
    int x = box.x(), y = box.y();
    if (horizontal) x = backwards ? box.x() - 1 : box.right();
    else y = backwards ? box.y() - 1 : box.bottom();
    const auto& styles = document_->worksheet_styles[section_];
    if (x >= header_width_ && y >= header_height_) {
      auto next = AddressAt(x, y);
      if (backwards && document_->worksheet_styles[section_].view != WorksheetStyles::View::kNormal) {
        const auto& block = document_->blocks[index];
        if (horizontal && block.column > 0) {
          next.column = std::lower_bound(columns_.begin(), columns_.end(), columns_[block.column]) - columns_.begin() - 1;
        } else if (!horizontal && block.row > 1) {
          const auto& rows = styles.row_geometry;
          next.row = rows.RowAtOffset(rows.Offset(block.row) - 1);
        } else return {};
      }
      if (CellRange{next, next}.IsValid()) {
        next = styles.Anchor(next);
        if (document_->CanSelectCell(section_, next)) return next;
      }
    }
    if (styles.select_locked && styles.select_unlocked) return {};
    const auto& cell = document_->blocks[index];
    return document_->NextProtectedCell(section_, {cell.row, cell.column}, horizontal, backwards);
  }
  gfx::Point OffsetFor(size_t i, gfx::Rect visible) const {
    const auto& [pane, box] = entries_.at(i);
    auto axis = [](int current, int viewport, int fixed, int start, int end) {
      if (start < current + fixed) return std::max(0, start - fixed);
      if (end > current + viewport) return std::max(0, std::min(start - fixed, end - viewport));
      return current;
    };
    return {pane % 3 == 1 ? visible.x() : axis(visible.x(), visible.width(), FixedWidth(), box.x(), box.right()),
            pane / 3 == 1 ? visible.y() : axis(visible.y(), visible.height(), FixedHeight(), box.y(), box.bottom())};
  }
  CellEdges Edges(CellAddress address, size_t style) const {
    CellEdges edges{};
    document_->worksheet_styles[section_].TableStyleAt(address, &edges);
    const auto& direct = document_->cell_styles[style].edges;
    for (size_t side = 0; side < edges.size(); ++side)
      if (direct[side].kind != CellBorder::kAbsent) edges[side] = direct[side];
    return edges;
  }
  void Materialize(size_t index) {
    const auto& [pane, box] = entries_.at(index);
    auto it = cells_.find(index);
    if (it == cells_.end()) {
      auto* cell = panes_[pane]->AddChildView(std::make_unique<views::View>());
      const auto& block = document_->blocks[index];
      cell->SetBorder(std::make_unique<SheetCellBorder>(Edges({block.row, block.column}, block.cell_style), gfx::Insets()));
      cell->SetUseDefaultFillLayout(true);
      it = cells_.emplace(index, cell).first;
      attach_.Run(cell, index);
    }
    it->second->SetBoundsRect(PaneBounds(cached_sources_[pane], box));
    const auto& cell = document_->blocks[index];
    if (auto preview = painted_[pane].find({cell.row, cell.column}); preview != painted_[pane].end())
      preview->second.accessible->SetIsIgnored(true);
  }
  void UpdateViewport(gfx::Rect visible) {
    if (visible.IsEmpty()) return;
    viewport_ = visible;
    // Each axis is split into heading, frozen cells, and scrolling cells.
    const std::array xs = {0, std::min(header_width_, visible.width()), std::min(FixedWidth(), visible.width()), visible.width()};
    const std::array ys = {0, std::min(header_height_, visible.height()), std::min(FixedHeight(), visible.height()), visible.height()};
    std::array<bool, 9> refresh{};
    std::set<CellAddress> visible_filters;
    for (int n = 0; n < 9; ++n) {
      const int x = n % 3, y = n / 3;
      gfx::Rect box(xs[x], ys[y], xs[x+1] - xs[x], ys[y+1] - ys[y]);
      auto source = box;
      source.Offset(x == 2 ? visible.x() : 0, y == 2 ? visible.y() : 0);
      if (SheetRTL()) box.set_x(visible.width() - box.right());
      box.Offset(visible.x(), visible.y());
      clips_[n]->SetBoundsRect(box);
      auto& cached = cached_sources_[n];
      if (source.IsEmpty()) {
        if (!cached.IsEmpty()) {
          cached = gfx::Rect();
          panes_[n]->SetBoundsRect(cached);
          if (note_overlays_[n]) note_overlays_[n]->SetBoundsRect(cached);
          refresh[n] = true;
        }
        continue;
      }
      // Move one layer per pane while the viewport stays inside its buffer.
      // Bound both sides so a resize also releases offscreen cell views.
      constexpr int kBuffer = 96;
      if (!cached.Contains(source) ||
          cached.width() - source.width() > 2 * kBuffer + 1 ||
          cached.height() - source.height() > 2 * kBuffer + 1) {
        cached = source;
        cached.Outset(gfx::Outsets::TLBR(
            y == 2 ? std::clamp(source.y() - ys[y], 0, kBuffer) : 0,
            x == 2 ? std::clamp(source.x() - xs[x], 0, kBuffer) : 0,
            y == 2 ? kBuffer : 0, x == 2 ? kBuffer : 0));
        panes_[n]->SchedulePaint();
        refresh[n] = true;
      }
      panes_[n]->SetBoundsRect(PaneBounds(source, cached));
      if (x && y) {
        ShowFilterButtons(n, source, visible_filters);
        ShowDrawings(n, source);
      }
      if (note_overlays_[n]) {
        note_overlays_[n]->SetBoundsRect(panes_[n]->bounds());
        if (refresh[n]) note_overlays_[n]->SchedulePaint();
      }
    }
    for (auto it = filter_buttons_.begin(); it != filter_buttons_.end();) {
      if (visible_filters.contains(it->first)) { ++it; continue; }
      auto* button = it->second.get();
      it = filter_buttons_.erase(it);
      button->parent()->RemoveChildViewT(button);
    }
    UpdateSelection();
    if (!std::ranges::contains(refresh, true)) return;
    std::set<size_t> wanted;
    std::set<std::pair<int, int>> headings;
    for (int n = 0; n < 9; ++n) {
      const int x = n % 3, y = n / 3;
      const auto& source = cached_sources_[n];
      if (!refresh[n]) continue;
      if (accessible_[n]) {
        accessible_[n]->SetBoundsRect(gfx::Rect(source.size()));
        auto& ax = accessible_[n]->GetViewAccessibility();
        for (auto it = painted_[n].begin(); it != painted_[n].end();) {
          if (!it->second.box.Intersects(source)) {
            auto removed = ax.RemoveVirtualChildView(it->second.accessible);
            it = painted_[n].erase(it);
          } else {
            it->second.accessible->SetBounds(gfx::RectF(PaneBounds(source, it->second.box)));
            ++it;
          }
        }
      }
      if (source.IsEmpty()) continue;
      auto header = [&](int index, gfx::Rect rect, std::u16string name) {
        auto key = std::pair(n, index);
        headings.insert(key);
        auto it = headers_.find(key);
        if (it == headers_.end()) {
          const auto& styles = document_->worksheet_styles[section_];
          for (const auto& sort : x ? styles.sorted_columns : styles.sorted_rows) {
            if (sort.index == index) name += (sort.descending ? u" ↓" : u" ↑") + base::FormatNumber(sort.priority);
          }
          auto* label = panes_[n]->AddChildView(std::make_unique<views::Label>(std::move(name)));
          label->SetCanProcessEventsWithinSubtree(false);
          it = headers_.emplace(key, label).first;
        }
        it->second->SetBoundsRect(PaneBounds(source, rect));
      };
      if (x && !y) {
        for (int pos = source.x(); pos < source.right();) {
          int col = ColumnAt(pos);
          if (col < 0 || col >= max_column_) break;
          auto name = CellAddress{1, col}.Name();
          name.pop_back();
          header(col, {header_width_ + ColumnOffset(col), 0, ColumnEnd(col+1) - ColumnOffset(col), header_height_}, base::ASCIIToUTF16(name));
          pos = header_width_ + ColumnEnd(col+1);
        }
      } else if (!x && y) {
        ForEachVisibleRow(source, [&](int row, int top, int bottom) {
          header(row, {0, top, header_width_, bottom - top}, base::NumberToString16(row));
        });
      } else if (x && y) {
        ShowScalars(n, source);
        const auto& band = bands_[n];
        auto it = std::ranges::upper_bound(band, source.y(), {}, &BandCell::bottom);
        for (; it != band.end(); ++it) {
          const auto& bounds = entries_.at(it->index).box;
          if (bounds.y() >= source.bottom()) break;
          if (!bounds.Intersects(source)) continue;
          const auto& cell = document_->blocks[it->index];
          const CellAddress address{cell.row, cell.column};
          const auto* rule = document_->worksheet_styles[section_].Validation(address);
          if (cell.HasStoredFormula() || document_->EnteredFormula(cell) || (rule && rule->show_list)) {
            wanted.insert(it->index);
          } else if (!painted_[n].contains(address)) {
            CacheCell(n, cell, bounds, it->index);
          }
        }
      }
    }
    for (auto it = headers_.begin(); it != headers_.end();) {
      if (!refresh[it->first.first] || headings.contains(it->first)) { ++it; continue; }
      auto* label = it->second.get();
      it = headers_.erase(it);
      label->parent()->RemoveChildViewT(label);
    }
    for (auto it = cells_.begin(); it != cells_.end();) {
      if (!refresh[entries_.at(it->first).pane] || wanted.contains(it->first)) { ++it; continue; }
      if (!release_.Run(it->first)) { Materialize(it->first); ++it; continue; }
      auto* cell = it->second.get();
      const auto& block = document_->blocks[it->first];
      auto& cache = painted_[entries_.at(it->first).pane];
      if (auto preview = cache.find({block.row, block.column}); preview != cache.end())
        preview->second.accessible->SetIsIgnored(false);
      it = cells_.erase(it);
      cell->parent()->RemoveChildViewT(cell);
    }
    for (auto index : wanted) Materialize(index);
  }
  void RefreshPaintedCells() {
    // Edits can change both displayed values and conditional formats.
    for (size_t n = 0; n < painted_.size(); ++n) {
      painted_[n].clear();
      if (accessible_[n]) accessible_[n]->GetViewAccessibility().RemoveAllVirtualChildViews();
    }
    cached_sources_.fill({});
    UpdateViewport(viewport_);
  }
  gfx::Size CalculatePreferredSize(const views::SizeBounds&) const override {
    return used_;
  }

 private:
  void ShowFilterButtons(int pane, const gfx::Rect& source, std::set<CellAddress>& visible) {
    const auto& styles = document_->worksheet_styles[section_];
    for (const auto& filter : styles.filters) {
      int row = filter.range.first.row;
      int top = header_height_ + RowOffset(row), bottom = header_height_ + RowEnd(row + 1);
      if (top >= source.bottom() || bottom <= source.y() || bottom <= top) continue;
      int first = std::max(filter.range.first.column, ColumnAt(source.x()));
      int last = std::min(filter.range.last.column, ColumnAt(source.right() - 1));
      for (int col = first; col <= last; ++col) {
        CellAddress header{row, col};
        if (CellPane(header) != pane || filter.hidden_buttons.contains(col)) continue;
        int side = std::min({16, bottom - top, ColumnEnd(col + 1) - ColumnOffset(col)});
        if (side <= 0) continue;
        gfx::Rect box(header_width_ + ColumnEnd(col + 1) - side, bottom - side, side, side);
        if (!box.Intersects(source) || !visible.insert(header).second) continue;
        auto& button = filter_buttons_[header];
        if (!button) {
          button = clips_[pane]->AddChildView(std::make_unique<SheetFilterButton>(*document_, section_, filter, col, filter_));
          button->SetPaintToLayer();
          button->layer()->SetFillsBoundsOpaquely(false);
        }
        button->SetBoundsRect(PaneBounds(source, box));
      }
    }
  }
  void PaintSelectionRanges(int pane, gfx::Canvas* canvas) {
    const auto& source = cached_sources_[pane];
    const auto color = GetColorProvider()->GetColor(ui::kColorFocusableBorderFocused);
    for (const auto& range : document_->worksheet_styles[section_].selected_ranges) {
      if (range.first == range.last && selected_address_ == range.first) continue;
      const int x = ColumnOffset(range.first.column), y = RowOffset(range.first.row);
      gfx::Rect box(header_width_ + x, header_height_ + y,
                    ColumnEnd(range.last.column + 1) - x, RowEnd(range.last.row + 1) - y);
      if (!box.Intersects(source)) continue;
      auto local = PaneBounds(source, box);
      canvas->FillRect(gfx::IntersectRects(local, gfx::Rect(source.size())), SkColorSetA(color, 28));
      canvas->DrawRect(gfx::RectF(local), color);
    }
  }
  void UpdateSelection() {
    // Clip each side separately so a merge extending outside a frozen pane
    // or viewport does not acquire a false border at the clipping edge.
    constexpr int thickness = 2;
    for (size_t n = 0; n < outlines_.size(); ++n) {
      auto* outline = outlines_[n].get();
      if (!outline) continue;
      auto* ranges = range_overlays_[n].get();
      ranges->SetVisible(!document_->worksheet_styles[section_].selected_ranges.empty());
      if (ranges->GetVisible()) {
        ranges->SetBoundsRect(panes_[n]->bounds());
        ranges->SchedulePaint();
      }
      auto box = PaneBounds(cached_sources_[n], selection_);
      box.Offset(panes_[n]->bounds().OffsetFromOrigin());
      const auto visible = gfx::IntersectRects(box, clips_[n]->GetLocalBounds());
      outline->SetVisible(!visible.IsEmpty());
      if (visible.IsEmpty()) continue;
      const auto sides = gfx::Insets::TLBR(
          std::max(0, thickness - (visible.y() - box.y())), std::max(0, thickness - (visible.x() - box.x())),
          std::max(0, thickness - (box.bottom() - visible.bottom())), std::max(0, thickness - (box.right() - visible.right())));
      if (!outline->GetBorder() || outline->GetBorder()->GetInsets() != sides)
        outline->SetBorder(views::CreateSolidSidedBorder(sides, ui::kColorFocusableBorderFocused));
      outline->SetBoundsRect(visible);
    }
  }
  gfx::Rect PaneBounds(const gfx::Rect& source, gfx::Rect box) const {
    box.Offset(-source.x(), -source.y());
    if (SheetRTL()) box.set_x(source.width() - box.right());
    return box;
  }
  int SheetX(const gfx::Rect& source, int local) const {
    return SheetRTL() ? source.right() - 1 - local : source.x() + local;
  }
  gfx::Size WholeSheetSize() const {
    return {header_width_ + ColumnEnd(max_column_), header_height_ + RowOffset(max_row_ + 1)};
  }
  void ExtendAtEdge(float dx, float dy) {
    auto* content = scroll_->contents();
    if (!content || viewport_.IsEmpty()) return;
    const auto visible = scroll_->GetVisibleRect();
    auto origin = viewport_.origin();
    if (dx < 0 && visible.right() >= content->width() - 1) origin.Offset(viewport_.width(), 0);
    if (dy < 0 && visible.bottom() >= content->height() - 1) origin.Offset(0, viewport_.height());
    if (origin != viewport_.origin()) AllowScrollOrigin(origin, viewport_.size());
  }
  std::optional<SheetTrack> HeaderBoundary(int pane, gfx::Point point) const {
    const bool row = pane / 3 != 0;
    const auto& source = cached_sources_[pane];
    const int pos = row ? point.y() + source.y() : SheetX(source, point.x());
    const int tolerance = std::max(1, base::ClampRound(4 / GetTransform().To2dScale().x()));
    // Probe both sides so either side of the one-pixel divider can grab it.
    for (int probe : {pos - tolerance, pos - 1, pos}) {
      if (probe < (row ? header_height_ : header_width_)) continue;
      int index = row ? RowAt(probe) : ColumnAt(probe);
      if (row ? ((index <= frozen_rows_) != (pane / 3 == 1)) :
                ((index < frozen_columns_) != (pane % 3 == 1))) continue;
      SheetTrack track{section_, row ? SheetAxis::kRow : SheetAxis::kColumn, index};
      if (!document_->CanResizeTrack(track)) continue;
      const int end = row ? header_height_ + RowEnd(index + 1) : header_width_ + ColumnEnd(index + 1);
      if (std::abs(pos - end) <= tolerance) return track;
    }
    return {};
  }
  void HideGuide() { guide_->SetVisible(false); }
  void DragBoundary(SheetTrack track, int delta, bool commit) {
    StopTouchpad();
    const bool row = track.axis == SheetAxis::kRow;
    const int i = track.index;
    const int start = row ? RowOffset(i) : ColumnOffset(i);
    const int original = (row ? RowEnd(i + 1) : ColumnEnd(i + 1)) - start;
    const int pixels = std::clamp(original + (SheetRTL() && !row ? -delta : delta), 1, row ? 546 : 255 * digit_width_);
    if (commit) {
      HideGuide();
      if (original != pixels)
        resize_.Run(track, row ? pixels * .75 : std::round(256. * pixels / digit_width_) / 256.);
      return;
    }
    const int at = start + pixels + (row ? header_height_ : header_width_);
    if (row) guide_->SetBounds(viewport_.x(), at + (i <= frozen_rows_ ? viewport_.y() : 0), viewport_.width(), 1);
    else {
      const int local = at - (i < frozen_columns_ ? 0 : viewport_.x());
      guide_->SetBounds(viewport_.x() + (SheetRTL() ? viewport_.width() - local : local), viewport_.y(), 1, viewport_.height());
    }
    guide_->SetVisible(true);
  }
  void OnCompositingShuttingDown(ui::Compositor*) override { StopTouchpad(); }
  void RemovedFromWidget() override {
    StopTouchpad();
    views::View::RemovedFromWidget();
  }
  void OnAnimationStep(base::TimeTicks timestamp) override {
    if (!IsDrawn() || !scroll_->contents()) {
      StopTouchpad();
      return;
    }
    // Update the virtual cells and frozen panes once for the frame that can
    // display them, even when the touchpad sends several samples per frame.
    auto delta = std::exchange(pending_scroll_, gfx::Vector2dF());
    if (fling_) {
      gfx::Vector2dF offset, velocity;
      if (!fling_->ComputeScrollOffset(timestamp, &offset, &velocity)) fling_.reset();
      delta += offset - fling_offset_;
      fling_offset_ = offset;
    }
    if (!fling_) scroll_frames_.Reset();
    ExtendAtEdge(delta.x(), delta.y());
    const auto offset = scroll_->CurrentOffset();
    const auto viewport = scroll_->GetVisibleRect().size();
    auto advance = [](float position, float delta, double& remainder, int limit) {
      const double next = std::clamp(position + remainder - delta, 0., double(std::max(0, limit)));
      const float rounded = static_cast<float>(std::round(next));
      remainder = next - rounded;
      return rounded;
    };
    const gfx::PointF target(
        advance(offset.x(), delta.x(), remainder_x_, scroll_->contents()->width() - viewport.width()),
        advance(offset.y(), delta.y(), remainder_y_, scroll_->contents()->height() - viewport.height()));
    if (target != offset) scroll_->ScrollToOffset(target);
  }
  gfx::Rect DrawingBounds(const SheetDrawing& d) const {
    auto point = [&](const SheetDrawing::Marker& m) {
      return gfx::Point(header_width_ + ColumnOffset(m.cell.column) + m.offset.x(),
                        header_height_ + RowOffset(m.cell.row) + m.offset.y());
    };
    auto start = point(d.from);
    int original_left = 0;
    if (d.two_cell && d.fixed_size) original_left = original_columns_[d.from.cell.column] + d.from.offset.x();
    if (d.fixed_origin) {
      const int x = d.two_cell ? original_left : d.absolute.x();
      const int y = d.two_cell ? d.original_top : d.absolute.y();
      int col = std::clamp(int(std::upper_bound(columns_.begin(), columns_.end(), x) - columns_.begin()) - 1, 0, max_column_ - 1);
      int row = document_->worksheet_styles[section_].row_geometry.RowAtOffset(y);
      start = {header_width_ + pages_x_.Offset(col, x), header_height_ + pages_y_.Offset(row, y)};
    }
    if (d.fixed_size) {
      if (!d.extent.IsEmpty() || !d.two_cell) return {start, d.extent};
      int right = original_columns_[d.to.cell.column] + d.to.offset.x();
      return {start, {std::max(0, right - original_left), std::max(0, d.original_bottom - d.original_top)}};
    }
    auto end = point(d.to);
    return {start, {std::max(0, end.x() - start.x()), std::max(0, end.y() - start.y())}};
  }
  void ShowDrawings(int pane, gfx::Rect source) {
    const auto& drawings = document_->worksheet_styles[section_].drawings;
    auto& shown = drawing_views_[pane];
    for (size_t i = 0; i < drawings.size(); ++i) {
      const auto& drawing = drawings[i];
      auto box = DrawingBounds(drawing);
      auto found = shown.find(i);
      if (!box.Intersects(source)) {
        if (found != shown.end()) {
          auto* view = found->second.get();
          shown.erase(found);
          clips_[pane]->RemoveChildViewT(view);
        }
        continue;
      }
      if (found == shown.end()) {
        base::RepeatingClosure action;
        if (drawing.destination) action = base::BindRepeating(drawing_link_, drawing.destination->first, drawing.destination->second);
        else if (!drawing.external.empty()) action = base::BindRepeating(&OpenOfficeLink, drawing.external.substr(1));
        auto* view = clips_[pane]->AddChildView(std::make_unique<WorksheetDrawingView>(*document_, drawing, box.size(), *loader_, std::move(action)));
        found = shown.emplace(i, view).first;
        auto next = std::next(found);
        if (next != shown.end()) clips_[pane]->ReorderChildView(view, clips_[pane]->GetIndexOf(next->second).value());
      }
      found->second->RefreshChart(*document_);
      found->second->SetBoundsRect(PaneBounds(source, box));
    }
  }
  const raw_ref<PictureLoader> loader_;
  DrawingLink drawing_link_;
  std::array<std::map<size_t, raw_ptr<WorksheetDrawingView>>, 9> drawing_views_;
  const raw_ref<views::ScrollView> scroll_;
  const std::unique_ptr<views::ScrollView::ScopedScrollSynchronizer> scroll_sync_;
  gfx::Vector2dF pending_scroll_, fling_offset_;
  std::optional<ui::PhysicsBasedFlingCurve> fling_;
  base::ScopedObservation<ui::Compositor, ui::CompositorAnimationObserver> scroll_frames_{this};
  double remainder_x_ = 0, remainder_y_ = 0;
  bool touchpad_active_ = false;
  struct Entry { int pane; gfx::Rect box; };
  struct BandCell { size_t index; int bottom; };
  int CellPane(CellAddress cell) const {
    return (cell.row <= frozen_rows_ ? 1 : 2) * 3 + (cell.column < frozen_columns_ ? 1 : 2);
  }
  int FixedWidth() const { return header_width_ + (frozen_columns_ ? ColumnEnd(frozen_columns_) : 0); }
  int FixedHeight() const { return header_height_ + (frozen_rows_ ? RowEnd(frozen_rows_ + 1) : 0); }
  int print_scale_ = 100;
  SheetPageAxis pages_x_, pages_y_;
  struct PrintRegion {
    CellRange cells;
    gfx::Rect bounds;
    SheetPageAxis x, y;
    int64_t first_page = 0;
  };
  std::vector<PrintRegion> print_regions_;
  int64_t print_count_ = 0;
  int ColumnOffset(int col) const { return pages_x_.Offset(col, columns_[col]); }
  int ColumnEnd(int exclusive) const { return pages_x_.Offset(exclusive - 1, columns_[exclusive]); }
  int RowOffset(int row) const { return pages_y_.Offset(row, document_->worksheet_styles[section_].row_geometry.Offset(row)); }
  int RowEnd(int exclusive) const { return pages_y_.Offset(exclusive - 1, document_->worksheet_styles[section_].row_geometry.Offset(exclusive)); }
  int header_width_ = 0, header_height_ = 0;
  static constexpr int max_column_ = 16384, max_row_ = SheetRowGeometry::kLastRow;
  int frozen_columns_, frozen_rows_;
  bool inherited_borders_ = false;
  gfx::Size used_, travel_;
  gfx::Rect viewport_;
  int digit_width_ = 1;
  raw_ptr<views::View> guide_ = nullptr;
  std::optional<gfx::Point> opening_offset_;
  std::vector<int> columns_, original_columns_;
  std::map<size_t, Entry> entries_;
  std::array<std::vector<BandCell>, 9> bands_;
  std::array<raw_ptr<views::View>, 9> panes_;
  std::array<raw_ptr<views::View>, 9> clips_;
  std::array<raw_ptr<views::View>, 9> outlines_{}, range_overlays_{}, note_overlays_{};
  std::optional<CellAddress> selected_address_;
  gfx::Rect selection_;
  std::array<raw_ptr<views::View>, 9> accessible_{};
  std::array<gfx::Rect, 9> cached_sources_;
  std::map<size_t, raw_ptr<views::View>> cells_;
  std::map<std::pair<int, int>, raw_ptr<views::Label>> headers_;
  const raw_ref<OfficeDocument> document_;
  const size_t section_;
  struct PaintedCell {
    gfx::Rect box;
    size_t style;
    size_t index;
    SkColor background;
    std::optional<CellDataBar> bar;
    std::optional<CellIcon> icon;
    std::unique_ptr<gfx::RenderText> text;
    raw_ptr<views::AXVirtualView> accessible;
  };
  std::array<std::map<CellAddress, PaintedCell>, 9> painted_;
  std::map<size_t, gfx::FontList> fonts_;

  Attach attach_;
  Release release_;
  base::RepeatingCallback<void(CellAddress, bool)> open_;
  Resize resize_;
  SheetFilterButton::Apply filter_;
  std::map<CellAddress, raw_ptr<SheetFilterButton>> filter_buttons_;
  int ColumnAt(int x) const {
    return std::upper_bound(columns_.begin(), columns_.end(), pages_x_.Raw(x - header_width_)) - columns_.begin() - 1;
  }
  int RowAt(int y) const {
    return document_->worksheet_styles[section_].row_geometry.RowAtOffset(pages_y_.Raw(y - header_height_));
  }
  CellAddress AddressAt(int x, int y) const {
    return {RowAt(y), ColumnAt(x)};
  }
  template <typename Visit>
  void ForEachVisibleRow(const gfx::Rect& source, Visit visit) const {
    document_->worksheet_styles[section_].row_geometry.VisitVisibleRows(
        pages_y_.Raw(source.y() - header_height_), pages_y_.Raw(source.bottom() - header_height_),
        [&](int row, int top, int bottom) {
          visit(row, header_height_ + pages_y_.Offset(row, top), header_height_ + pages_y_.Offset(row, bottom));
        });
  }
  PaintedCell PrepareCell(const Block& cell, gfx::Rect box, size_t index) {
    auto render = gfx::RenderText::CreateRenderText();
    render->SetCursorEnabled(false);
    auto font = fonts_.find(cell.cell_style);
    if (font == fonts_.end()) font = fonts_.emplace(cell.cell_style, SheetFont(*document_, cell)).first;
    render->SetFontList(font->second);
    const auto result = document_->CalculatedValue(cell);
    std::optional<uint32_t> color;
    const auto style = document_->ConditionalStyle(cell, result);
    auto formula = GridFormula(*document_, cell);
    render->SetText(formula.empty() ? SheetDisplayText(*document_, cell, result, &color, &style) : formula);
    AlignSheetText(*document_, cell, *render, false, result, !formula.empty());
    render->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
    const SkColor fill = StyleSheetText(*document_, cell, *render, style, color);
    auto bar = style.bar;
    if (bar && !formula.empty()) bar->show_value = true;
    return {box, cell.cell_style, index, fill, bar, formula.empty() ? style.icon : std::nullopt, std::move(render), nullptr};
  }
  void CacheCell(int pane, const Block& cell, gfx::Rect box, size_t index) {
    auto prepared = PrepareCell(cell, box, index);
    const CellAddress address{cell.row, cell.column};
    auto ax = std::make_unique<WorksheetAccessibleCell>(base::BindRepeating(open_, address, true));
    ax->SetName(cell.caption.empty() ? base::ASCIIToUTF16(address.Name()) : cell.caption);
    ax->SetValue(prepared.text->text());
    const auto& notes = document_->worksheet_styles[section_].notes;
    if (auto it = notes.find(address); it != notes.end())
      ax->SetDescription(it->second.comment.author + u"\n" + it->second.comment.text);
    ax->SetTableCellRowIndex(address.row - 1);
    ax->SetTableCellColumnIndex(address.column);
    ax->SetBounds(gfx::RectF(PaneBounds(cached_sources_[pane], box)));
    ax->SetIsIgnored(cells_.contains(index));
    prepared.accessible = ax.get();
    painted_[pane].emplace(address, std::move(prepared));
    accessible_[pane]->GetViewAccessibility().AddVirtualChildView(std::move(ax));
  }
  void ShowScalars(int pane, gfx::Rect source) {
    const auto& styles = document_->worksheet_styles[section_];
    if (styles.scalars->empty()) return;
    const int first_col = ColumnAt(source.x());
    const int last_col = ColumnAt(source.right() - 1);
    ForEachVisibleRow(source, [&](int row, int top, int bottom) {
      const CellAddress first{row, first_col};
      for (auto it = styles.scalars->lower_bound(first); it != styles.scalars->end(); ++it) {
        const auto& [addr, scalar] = *it;
        if (addr.row != first.row || addr.column > last_col) break;
        if (painted_[pane].contains(addr) || styles.Hidden(addr) || styles.Anchor(addr) != addr) continue;
        const size_t i = document_->CellPosition(section_, addr);
        if (i < document_->blocks.size()) {
          const auto& block = document_->blocks[i];
          if (block.section == section_ && block.row == addr.row && block.column == addr.column) continue;
        }
        const gfx::Rect box(header_width_ + ColumnOffset(addr.column), top,
                            ColumnEnd(addr.column + 1) - ColumnOffset(addr.column), bottom - top);
        CacheCell(pane, document_->ExpandScalar(section_, addr, scalar), box, SIZE_MAX);
      }
    });
  }
  void ClickCell(int pane, gfx::Point point) {
    const auto& source = cached_sources_[pane];
    const int x = SheetX(source, point.x()), y = source.y() + point.y();
    auto cell = AddressAt(x, y);
    if (CellRange{cell, cell}.IsValid() && x >= header_width_ + ColumnOffset(cell.column) &&
        y >= header_height_ + RowOffset(cell.row)) open_.Run(cell, false);
  }
  void PaintNotes(int pane, gfx::Canvas* canvas) {
    const auto& styles = document_->worksheet_styles[section_];
    const auto& source = cached_sources_[pane];
    auto point = [&](int col, int row, int dx, int dy) {
      return gfx::Point(header_width_ + ColumnOffset(col) + dx, header_height_ + RowOffset(row + 1) + dy);
    };
    for (const auto& [addr, note] : styles.notes) {
      if (styles.Hidden(addr)) continue;
      auto corner = point(addr.column + 1, addr.row - 1, 0, 0);
      gfx::Rect mark(corner.x() - 6, corner.y(), 6, 6);
      if (mark.Intersects(source)) {
        const auto box = PaneBounds(source, mark);
        const float x = SheetRTL() ? box.x() : box.right(), y = box.y();
        cc::PaintFlags flag;
        flag.setColor(SK_ColorRED);
        canvas->sk_canvas()->drawPath(SkPath::Polygon({{x, y}, {x + (SheetRTL() ? 6 : -6), y}, {x, y + 6}}, true), flag);
      }
      if (!note.visible) continue;
      gfx::Rect card(corner.x() + 2, corner.y() + 4, 160, 72);
      if (note.anchor) {
        const auto& a = *note.anchor;
        const auto start = point(a[0], a[2], a[1], a[3]), end = point(a[4], a[6], a[5], a[7]);
        if (end.x() > start.x() && end.y() > start.y())
          card = gfx::Rect(start, gfx::Size(end.x() - start.x(), end.y() - start.y()));
      }
      if (!card.Intersects(source)) continue;
      card = PaneBounds(source, card);
      canvas->FillRect(card, SkColorSetRGB(255, 255, 225));
      canvas->DrawRect(gfx::RectF(card), SK_ColorBLACK);
      card.Inset(2);
      canvas->DrawStringRectWithFlags(note.comment.text, gfx::FontList(), SK_ColorBLACK, card,
          gfx::Canvas::TEXT_ALIGN_TO_HEAD | gfx::Canvas::MULTI_LINE | gfx::Canvas::CHARACTER_BREAKABLE);
    }
  }
  void PaintCell(gfx::Canvas* canvas, gfx::Rect box, CellAddress address, const PaintedCell& cell, bool title) {
    const auto& styles = document_->worksheet_styles[section_];
    const auto edges = Edges(address, cell.style);
    if (styles.DrawGridlines())
      box.Inset(gfx::Insets::TLBR(edges[2].kind == CellBorder::kAbsent, edges[0].kind == CellBorder::kAbsent,
                                  edges[3].kind == CellBorder::kAbsent, edges[1].kind == CellBorder::kAbsent));
    if (box.IsEmpty() || !canvas->IntersectsClipRect(gfx::RectToSkRect(box))) return;
    canvas->Save();
    canvas->ClipRect(box);
    canvas->FillRect(box, cell.background);
    PaintDataBar(*canvas, box, cell.bar);
    SheetCellBorder border(edges, gfx::Insets::VH(0, 2));
    border.PaintBounds(canvas, box);
    box.Inset(border.GetInsets());
    if (!title && styles.HasFilterButton(address)) box.Inset(gfx::Insets::TLBR(0, SheetRTL() ? 16 : 0, 0, SheetRTL() ? 0 : 16));
    if (!box.IsEmpty()) {
      if (cell.icon) {
        PaintCellIcon(*canvas, box, *cell.icon);
        box.Inset(gfx::Insets::TLBR(0, cell.icon->rtl ? 0 : 16, 0, cell.icon->rtl ? 16 : 0));
      }
      cell.text->SetDisplayRect(box);
      if ((!cell.icon || cell.icon->show_value) && (!cell.bar || cell.bar->show_value)) cell.text->Draw(canvas);
    }
    canvas->Restore();
  }
  void PaintTitleBand(gfx::Canvas* canvas, gfx::Rect source, gfx::Rect paper, gfx::Point original) {
    const auto& styles = document_->worksheet_styles[section_];
    auto visible = gfx::IntersectRects(source, paper);
    if (visible.IsEmpty()) return;
    const int dx = paper.x() - original.x(), dy = paper.y() - original.y();
    visible.Offset(-dx, -dy);
    auto column = [&](int pixel) {
      return std::clamp(int(std::upper_bound(columns_.begin(), columns_.end(), pixel) - columns_.begin()) - 1,
                        0, max_column_ - 1);
    };
    CellRange range{{styles.row_geometry.RowAtOffset(visible.y()), column(visible.x())},
                    {styles.row_geometry.RowAtOffset(visible.bottom() - 1), column(visible.right() - 1)}};
    canvas->Save();
    canvas->ClipRect(PaneBounds(source, paper));
    canvas->FillRect(PaneBounds(source, paper), SK_ColorWHITE);
    if (styles.print_page.gridlines) {
      constexpr SkColor grid = SkColorSetRGB(220, 220, 220);
      for (int c = range.first.column; c <= range.last.column; ++c) {
        canvas->FillRect(PaneBounds(source, {columns_[c + 1] + dx - 1, paper.y(), 1, paper.height()}), grid);
      }
      styles.row_geometry.VisitVisibleRows(visible.y(), visible.bottom(), [&](int, int, int end) {
        canvas->FillRect(PaneBounds(source, {paper.x(), dy + end - 1, paper.width(), 1}), grid);
      });
    }
    auto paint = [&](const Block& cell) {
      const CellAddress addr{cell.row, cell.column};
      if (styles.Hidden(addr) || styles.Anchor(addr) != addr) return true;
      int c = cell.column, r = cell.row;
      int right = std::min(max_column_, c + std::max(1, cell.grid_span));
      int bottom = std::min(max_row_ + 1, std::max(r, cell.merge_end_row) + 1);
      auto rect = PaneBounds(source, {columns_[c] + dx, styles.row_geometry.Offset(r) + dy,
          columns_[right] - columns_[c], styles.row_geometry.Offset(bottom) - styles.row_geometry.Offset(r)});
      PaintCell(canvas, rect, addr, PrepareCell(cell, rect, SIZE_MAX), true);
      return true;
    };
    document_->VisitSheetCells(section_, range, paint);
    // A merged title may start outside the viewport while its text is visible.
    for (const auto& merge : styles.merges) {
      if (!range.Contains(merge.first) && merge.first.row <= range.last.row && merge.last.row >= range.first.row &&
          merge.first.column <= range.last.column && merge.last.column >= range.first.column)
        document_->VisitSheetCells(section_, {merge.first, merge.first}, paint);
    }
    canvas->Restore();
  }

  void PaintPrintPage(gfx::Canvas* canvas, gfx::Rect source, const SheetPageAxis::Page& x, int col,
                      const SheetPageAxis::Page& y, int row, const PrintRegion& region) {
    int left = x.origin + header_width_ + pages_x_.margin(), top = y.origin + header_height_ + pages_y_.margin();
    if (x.title) PaintTitleBand(canvas, source, {left, top + y.title, x.title, y.length}, {x.title_raw, y.raw});
    if (y.title) PaintTitleBand(canvas, source, {left + x.title, top, x.length, y.title}, {x.raw, y.title_raw});
    if (x.title && y.title) PaintTitleBand(canvas, source, {left, top, x.title, y.title}, {x.title_raw, y.title_raw});
    const auto& print = document_->worksheet_styles[section_].print_page;
    const int64_t ordinal = region.first_page + (print.over_then_down ? int64_t(row) * region.x.count() + col :
                                                                        int64_t(col) * region.y.count() + row);
    const int64_t number = print.first_number + ordinal;
    const auto& pair = print.head_foot[print.different_first && !ordinal ? 2 : print.different_even && number % 2 == 0 ? 1 : 0];
    auto scaled = [&](int n) { return base::ClampRound(n * 100. / print_scale_); };
    auto draw = [&](std::u16string_view code, bool footer) {
      if (code.empty()) return;
      struct Font {
        bool italic = false, bold = false, underline = false, strike = false;
        int points = 11;
        SkColor color = SK_ColorBLACK;
        std::string family;
      };
      std::array<std::u16string, 3> parts;
      std::array<std::map<size_t, Font>, 3> formats;
      for (auto& part : formats) part.try_emplace(0);
      int side = 1;
      auto format = [&]() -> Font& {
        auto& part = formats[side];
        return part.try_emplace(parts[side].size(), part.rbegin()->second).first->second;
      };
      for (size_t i = 0; i < code.size(); ++i) {
        if (code[i] != u'&' || i + 1 == code.size()) { parts[side] += code[i]; continue; }
        char16_t field = code[++i];
        switch (field) {
          case u'L': side = 0; break;
          case u'C': side = 1; break;
          case u'R': side = 2; break;
          case u'&': parts[side] += u'&'; break;
          case u'A': parts[side] += document_->sections[section_]; break;
          case u'D': parts[side] += base::TimeFormatShortDate(base::Time::Now()); break;
          case u'T': parts[side] += base::TimeFormatTimeOfDay(base::Time::Now()); break;
          case u'Z': parts[side] += document_->path.DirName().AsEndingWithSeparator().LossyDisplayName(); break;
          case u'F': parts[side] += document_->path.BaseName().LossyDisplayName(); break;
          case u'P': parts[side] += base::NumberToString16(number); break;
          case u'N': parts[side] += base::NumberToString16(print_count_); break;
          case u'"': {
            auto end = code.find(u'"', i + 1);
            if (end != code.npos) {
              auto spec = code.substr(i + 1, end - i - 1);
              size_t comma = spec.find(u',');
              auto family = spec.substr(0, comma);
              auto& font = format();
              font.family = family == u"-" ? "" : base::UTF16ToUTF8(family);
              if (comma != spec.npos) {
                auto style = base::ToLowerASCII(spec.substr(comma + 1));
                font.italic = style.contains(u"italic");
                font.bold = style.contains(u"bold");
              }
              i = end;
            }
            break;
          }
          case u'B': { auto& f = format(); f.bold = !f.bold; break; }
          case u'I': { auto& f = format(); f.italic = !f.italic; break; }
          case u'U': case u'E': { auto& f = format(); f.underline = !f.underline; break; }
          case u'S': { auto& f = format(); f.strike = !f.strike; break; }
          case u'X': case u'Y': case u'G': break;
          case u'K': {
            if (code.size() - i > 6) {
              uint32_t rgb = 0;
              if (base::HexStringToUInt(base::UTF16ToUTF8(code.substr(i + 1, 6)), &rgb))
                format().color = SK_ColorBLACK | rgb;
              i += 6;
            }
            break;
          }
          default:
            if (base::IsAsciiDigit(field)) {
              size_t begin = i;
              while (i + 1 < code.size() && base::IsAsciiDigit(code[i + 1])) ++i;
              int points = 0;
              if (base::StringToInt(code.substr(begin, i - begin + 1), &points)) format().points = std::clamp(points, 1, 409);
            } else { parts[side] += u'&'; parts[side] += field; }
        }
      }
      const int margin_left = print.align_margins ? pages_x_.margin() : scaled(67);
      const int margin_right = scaled(print.align_margins ? print.margins.right() : 67);
      const int width = std::max(1, x.paper - margin_left - margin_right);
      for (int n = 0; n < 3; ++n) {
        if (parts[n].empty()) continue;
        auto text = gfx::RenderText::CreateRenderText();
        text->SetCursorEnabled(false);
        text->SetMultiline(true);
        text->SetText(parts[n]);
        text->SetFontList(gfx::FontList(gfx::Font(document_->normal_font, 15)));
        text->SetHorizontalAlignment(n == 0 ? gfx::ALIGN_LEFT : n == 1 ? gfx::ALIGN_CENTER : gfx::ALIGN_RIGHT);
        for (auto it = formats[n].begin(); it != formats[n].end(); ++it) {
          auto next = std::next(it);
          gfx::Range range(it->first, next == formats[n].end() ? parts[n].size() : next->first);
          if (range.is_empty()) continue;
          const auto& f = it->second;
          int pixels = base::ClampRound(f.points * 4. / 3);
          text->ApplyFontSizeOverride(print.scale_header ? pixels : scaled(pixels), range);
          if (!f.family.empty()) text->ApplyFontFamily(f.family, range);
          text->ApplyColor(f.color, range);
          text->ApplyStyle(gfx::TEXT_STYLE_ITALIC, f.italic, range);
          text->ApplyStyle(gfx::TEXT_STYLE_UNDERLINE, f.underline, range);
          text->ApplyStyle(gfx::TEXT_STYLE_STRIKE, f.strike, range);
          text->ApplyWeight(f.bold ? gfx::Font::Weight::BOLD : gfx::Font::Weight::NORMAL, range);
        }
        text->SetDisplayRect(gfx::Rect(width, y.paper));
        const int height = text->GetStringSize().height();
        int pos = y.origin + header_height_ + (footer ? y.paper - scaled(print.footer_margin) - height : scaled(print.header_margin));
        auto box = PaneBounds(source, {x.origin + header_width_ + margin_left, pos, width, height});
        text->SetDisplayRect(box);
        text->Draw(canvas);
      }
    };
    draw(pair.header, false);
    draw(pair.footer, true);
  }
  void PaintGrid(int pane, gfx::Canvas* canvas) {
    const auto& source = cached_sources_[pane];
    canvas->FillRect(gfx::Rect(source.size()), SK_ColorWHITE);
    constexpr SkColor color = SkColorSetRGB(220, 220, 220);
    const auto& styles = document_->worksheet_styles[section_];
    for (int x = source.x(); styles.DrawGridlines() && x < source.right();) {
      int col = ColumnAt(x);
      if (col < 0 || col >= max_column_) break;
      x = header_width_ + ColumnEnd(col + 1);
      canvas->FillRect(PaneBounds(source, {x - 1, source.y(), 1, source.height()}), color);
    }
    ForEachVisibleRow(source, [&](int row, int top, int bottom) {
      if (styles.DrawGridlines()) canvas->FillRect({0, bottom - source.y() - 1, source.width(), 1}, color);
      if (!styles.conditions.empty() || !styles.tables.empty() || inherited_borders_) {
        Block blank;
        blank.row = row;
        blank.section = section_;
        for (int x = source.x(); x < source.right();) {
          blank.column = ColumnAt(x);
          if (blank.column < 0 || blank.column >= max_column_) break;
          int left = header_width_ + ColumnOffset(blank.column);
          x = header_width_ + ColumnEnd(blank.column + 1);
          const auto rect = PaneBounds(source, {left, top, x - left, bottom - top});
          const CellAddress addr{row, blank.column};
          if (painted_[pane].contains(addr) || styles.Anchor(addr) != addr) continue;
          blank.cell_style = styles.At(addr);
          auto fill = document_->ConditionalStyle(blank).fill;
          if (!fill) fill = document_->cell_styles[blank.cell_style].appearance.fill;
          if (!fill) fill = styles.TableStyleAt(addr).fill;
          if (fill) canvas->FillRect(rect, SK_ColorBLACK | *fill);
          if (inherited_borders_ || !styles.tables.empty())
            SheetCellBorder(Edges(addr, blank.cell_style), {}).PaintBounds(canvas, rect);
        }
      }
    });
    for (const auto& [address, cell] : painted_[pane]) {
      if (cells_.contains(cell.index)) continue;
      PaintCell(canvas, PaneBounds(source, cell.box), address, cell, false);
    }
    if (styles.view == WorksheetStyles::View::kPageBreakPreview) {
      canvas->Save();
      for (const auto& region : print_regions_) {
        auto area = region.bounds;
        area.Offset(header_width_, header_height_);
        canvas->sk_canvas()->clipRect(gfx::RectToSkRect(PaneBounds(source, area)), SkClipOp::kDifference, false);
      }
      canvas->FillRect(gfx::Rect(source.size()), SkColorSetARGB(92, 80, 80, 80));
      canvas->Restore();
      auto draw_break = [&](gfx::Rect boundary, int at, bool manual, bool vertical) {
        boundary.Offset(header_width_, header_height_);
        if (vertical) { boundary.set_x(header_width_ + at); boundary.set_width(manual ? 2 : 1); }
        else { boundary.set_y(header_height_ + at); boundary.set_height(manual ? 2 : 1); }
        auto line = PaneBounds(source, boundary);
        line.Intersect(gfx::Rect(source.size()));
        if (line.IsEmpty()) return;
        constexpr SkColor blue = SkColorSetRGB(48, 81, 192);
        if (manual) canvas->FillRect(line, blue);
        else {
          const int end = vertical ? line.bottom() : line.right();
          for (int p = vertical ? line.y() : line.x(); p < end; p += 6) {
            int n = std::min(3, end - p);
            canvas->FillRect(vertical ? gfx::Rect(line.x(), p, 1, n) : gfx::Rect(p, line.y(), n, 1), blue);
          }
        }
      };
      for (const auto& region : print_regions_) {
        region.x.BreakLines(source.x() - header_width_, source.right() - header_width_,
                            [&](int at, bool manual) { draw_break(region.bounds, at, manual, true); });
        region.y.BreakLines(source.y() - header_height_, source.bottom() - header_height_,
                            [&](int at, bool manual) { draw_break(region.bounds, at, manual, false); });
      }
    } else if (styles.view == WorksheetStyles::View::kPageLayout) {
      for (bool gutters : {false, true}) {
        const SkColor paper = gutters ? SkColorSetRGB(222, 222, 222) : SK_ColorWHITE;
        pages_x_.PaintMargins(source.x() - header_width_, source.right() - header_width_, gutters, [&](int start, int length) {
          canvas->FillRect(PaneBounds(source, {header_width_ + start, source.y(), length, source.height()}), paper);
        });
        pages_y_.PaintMargins(source.y() - header_height_, source.bottom() - header_height_, gutters, [&](int start, int length) {
          canvas->FillRect({0, header_height_ + start - source.y(), source.width(), length}, paper);
        });
      }
      for (const auto& region : print_regions_) {
        auto visit = [](const SheetPageAxis& local, const SheetPageAxis& sheet, int first, int last, auto draw) {
          // Include the preceding page when only its footer or trailing margin is visible.
          local.VisitPrinted(std::min(sheet.Raw(first), local.PrintEnd() - 1), base::ClampAdd(sheet.Raw(last), 1), [&](auto page, int index) {
            page.origin = sheet.Offset(page.track, page.raw) - sheet.margin() - page.title;
            if (page.origin < last && base::ClampAdd(page.origin, page.paper) > first) draw(page, index);
          });
        };
        visit(region.y, pages_y_, source.y() - header_height_, source.bottom() - header_height_, [&](const auto& y, int row) {
          visit(region.x, pages_x_, source.x() - header_width_, source.right() - header_width_, [&](const auto& x, int col) {
            PaintPrintPage(canvas, source, x, col, y, row, region);
          });
        });
      }
    }
  }
};
BEGIN_METADATA(WorksheetGrid)
END_METADATA

// The scroll view measures scaled bounds. Its child keeps document coordinates
// for text input, pointer hit testing and layout.
class ScaledSheet : public views::View {
  METADATA_HEADER(ScaledSheet, views::View)
 public:
  ScaledSheet(std::unique_ptr<views::View> sheet, std::optional<gfx::Point> slide_origin)
      : slide_origin_(slide_origin) {
    if (slide_origin_) slide_origin_->Offset(24, 16);
    SetUseDefaultFillLayout(false);
    sheet_ = AddChildView(std::move(sheet));
    sheet_->SetPaintToLayer(views::AsViewClass<WorksheetGrid>(sheet_) ? ui::LAYER_NOT_DRAWN : ui::LAYER_TEXTURED);
    sheet_->layer()->SetFillsBoundsOpaquely(false);
  }
  void FitToViewport(base::RepeatingCallback<void(double)> on_scale) {
    on_fit_scale_ = std::move(on_scale);
    PreferredSizeChanged();
  }
  void SetScale(double scale) {
    on_fit_scale_.Reset();
    scale_ = scale;
    sheet_->SetTransform(gfx::Transform::MakeScale(scale));
    PreferredSizeChanged();
  }
  gfx::Size CalculatePreferredSize(const views::SizeBounds&) const override {
    // In fit mode the ScrollView supplies the viewport as the content bounds.
    if (on_fit_scale_) return gfx::Size(1, 1);
    auto extent = gfx::ScaleToCeiledSize(SourceSize(), scale_);
    if (slide_origin_ && parent()) {
      auto axis = [&](int natural, int origin, int viewport) {
        return std::max(natural + base::ClampCeil(scale_ * std::max(0, -origin)),
                        viewport + base::ClampCeil(scale_ * std::max(0, origin)));
      };
      extent.SetSize(axis(extent.width(), slide_origin_->x(), parent()->width()),
                     axis(extent.height(), slide_origin_->y(), parent()->height()));
    }
    return extent;
  }
  void Layout(PassKey) override {
    if (on_fit_scale_) {
      const auto source = sheet_->GetPreferredSize();
      if (!source.IsEmpty() && !size().IsEmpty()) {
        scale_ = std::min(double(width()) / source.width(), double(height()) / source.height());
        const auto display = gfx::ScaleToRoundedSize(source, scale_);
        const gfx::Rect centered((width() - display.width()) / 2, (height() - display.height()) / 2,
                                 source.width(), source.height());
        sheet_->SetBoundsRect(GetMirroredRect(centered));
        sheet_->SetTransform(gfx::Transform::MakeScale(scale_));
        on_fit_scale_.Run(scale_);
      }
    } else {
      gfx::Rect bounds(SourceSize());
      if (slide_origin_) bounds.Offset(base::ClampRound(scale_ * std::max(0, -slide_origin_->x())),
                                      base::ClampRound(scale_ * std::max(0, -slide_origin_->y())));
      sheet_->SetBoundsRect(slide_origin_ ? GetMirroredRect(bounds) : bounds);
    }
    LayoutSuperclass<views::View>(this);
  }
  void ScrollRectToVisible(const gfx::Rect& rect) override {
    // Descendants propagate caret rectangles in the unscaled sheet's units.
    if (!on_fit_scale_) views::View::ScrollRectToVisible(sheet_->ConvertRectToParent(rect));
  }
 private:
  gfx::Size SourceSize() const {
    auto size = sheet_->GetPreferredSize();
    if (parent()) {
      if (auto* grid = views::AsViewClass<WorksheetGrid>(sheet_))
        size.SetToMax(grid->MinimumScrollExtent(gfx::ScaleToCeiledSize(parent()->size(), 1. / scale_)));
      else size.set_width(std::max(size.width(), parent()->width()));
    }
    return size;
  }
  std::optional<gfx::Point> slide_origin_;
  double scale_ = 1.0;
  base::RepeatingCallback<void(double)> on_fit_scale_;
  raw_ptr<views::View> sheet_;
};
BEGIN_METADATA(ScaledSheet)
END_METADATA

class NavigationPane : public views::View, public ui::TableModel, public views::TableViewObserver {
  METADATA_HEADER(NavigationPane, views::View)
 public:
  explicit NavigationPane(base::RepeatingCallback<void(size_t)> jump) : jump_(std::move(jump)) {
    SetPreferredSize(gfx::Size(160, 0));
    SetUseDefaultFillLayout(true);
    ui::TableColumn column;
    column.percent = 1.0f;
    auto table = std::make_unique<views::TableView>(this,
        std::vector<ui::TableColumn>{column}, views::TableType::kTextOnly, true);
    table_ = table.get();
    table_->SetSelectOnFocus(false);
    table_->GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_NAVIGATION));
    table_->SetObserver(this);
    AddChildView(views::TableView::CreateScrollViewWithTable(std::move(table), false));
  }
  ~NavigationPane() override {
    table_->SetObserver(nullptr);
    table_->SetModel(nullptr);
  }
  void Update(size_t count, size_t selected) {
    base::AutoReset<bool> updating(&updating_, true);
    if (count_ != count) {
      size_t previous = count_;
      bool append = count > count_;
      count_ = count;
      if (append) observer_->OnItemsAdded(previous, count - previous);
      else observer_->OnModelChanged();
    }
    if (selected < count && table_->GetFirstSelectedRow() != selected) table_->Select(selected);
  }
  size_t RowCount() const override { return count_; }
  std::u16string GetText(size_t row, int) const override {
    return l10n_util::GetStringFUTF16(IDS_CROFFICE_PAGE_NUMBER,
                                      base::FormatNumber(row + 1));
  }
  void SetObserver(ui::TableModelObserver* observer) override { observer_ = observer; }
  void OnSelectionChanged() override {
    if (!updating_ && table_->GetFirstSelectedRow()) jump_.Run(*table_->GetFirstSelectedRow());
  }
 private:
  size_t count_ = 0;
  bool updating_ = false;
  raw_ptr<ui::TableModelObserver> observer_ = nullptr;
  raw_ptr<views::TableView> table_;
  base::RepeatingCallback<void(size_t)> jump_;
};
BEGIN_METADATA(NavigationPane)
END_METADATA

constexpr int kSlideNumberGutter = 32;
constexpr int kSlideTrailingGutter = 22;

double SlideThumbnailScale(gfx::Size paper, int pane_width) {
  const int available = std::max(1, pane_width - kSlideNumberGutter - kSlideTrailingGutter);
  return std::min(double(available) / paper.width(), 1.25 * available / paper.height());
}

class SlideThumbnailButton : public views::Button {
  METADATA_HEADER(SlideThumbnailButton, views::Button)
 public:
  SlideThumbnailButton(size_t index, const gfx::Size& paper, PressedCallback jump)
      : views::Button(std::move(jump)), number_(base::FormatNumber(index + 1)) {
    SetFocusBehavior(FocusBehavior::ACCESSIBLE_ONLY);
    GetViewAccessibility().SetRole(ax::mojom::Role::kListBoxOption);
    GetViewAccessibility().SetName(l10n_util::GetStringFUTF16(IDS_CROFFICE_SLIDE_NUMBER, number_));
    GetViewAccessibility().SetIsLeaf(true);
    SetMirrored(false);
    SetUseDefaultFillLayout(false);
    SetPaintToLayer();
    layer()->SetFillsBoundsOpaquely(false);
    preview_ = AddChildView(std::make_unique<views::View>());
    preview_->SetCanProcessEventsWithinSubtree(false);
    preview_->SetUseDefaultFillLayout(false);
    preview_->SetMirrored(false);
    preview_->SetBoundsRect(gfx::Rect(paper));
    preview_->SetPaintToLayer();
    preview_->layer()->SetMasksToBounds(true);
    preview_->layer()->SetFillsBoundsOpaquely(false);
  }

  void FitPreview(int pane_width, double scale) {
    const auto size = gfx::ScaleToCeiledSize(preview_->size(), scale);
    const int available = pane_width - kSlideNumberGutter - kSlideTrailingGutter;
    gfx::Rect frame(kSlideNumberGutter + (available - size.width()) / 2, 6, size.width(), size.height());
    if (frame_ == frame && scale_ == scale) return;
    scale_ = scale;
    frame_ = frame;
    gfx::Transform placement;
    placement.Translate(frame_.x(), frame_.y());
    placement.Scale(scale, scale);
    preview_->SetTransform(placement);
    SchedulePaint();
  }

  void SetSlide(std::unique_ptr<views::View> slide) {
    preview_->RemoveAllChildViews();
    if (slide) {
      slide->SetBoundsRect(preview_->GetLocalBounds());
      preview_->AddChildView(std::move(slide));
    }
  }

  void SetCurrent(bool current) {
    if (current == current_) return;
    current_ = current;
    GetViewAccessibility().SetIsSelected(current);
    SchedulePaint();
  }

  void OnPaintBackground(gfx::Canvas* canvas) override {
    const auto* colors = GetColorProvider();
    const auto ink = colors->GetColor(current_ ? ui::kColorSysPrimary : ui::kColorSysOnSurfaceSecondary);
    canvas->DrawStringRectWithFlags(number_, gfx::FontList(), ink,
        gfx::Rect(1, frame_.y(), 25, 20), gfx::Canvas::TEXT_ALIGN_RIGHT);
    auto border = frame_;
    border.Outset(current_ ? 2 : 1);
    canvas->FillRect(border, current_ || GetState() == STATE_HOVERED ? ink :
                     colors->GetColor(ui::kColorSysNeutralOutline));
    canvas->FillRect(frame_, SK_ColorWHITE);
  }

 private:
  std::u16string number_;
  gfx::Rect frame_;
  double scale_ = 0;
  raw_ptr<views::View> preview_;
  bool current_ = false;
};
BEGIN_METADATA(SlideThumbnailButton)
END_METADATA

class SlideNavigationPane : public views::ScrollView,
                           public views::ContextMenuController,
                           public ui::SimpleMenuModel::Delegate {
  METADATA_HEADER(SlideNavigationPane, views::ScrollView)
 public:
  using Render = base::RepeatingCallback<std::unique_ptr<views::View>(size_t)>;
  SlideNavigationPane(base::RepeatingCallback<void(size_t)> jump, Render render,
                      base::RepeatingCallback<void(size_t)> play)
      : ScrollView(ScrollWithLayers::kEnabled), jump_(std::move(jump)), render_(std::move(render)),
        play_(std::move(play)), menu_(this) {
    menu_.AddItemWithStringId(IDS_CROFFICE_PLAY_FROM_SLIDE, IDS_CROFFICE_PLAY_FROM_SLIDE);
    set_context_menu_controller(this);
    SetFocusBehavior(FocusBehavior::ALWAYS);
    GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_NAVIGATION));
    SetHorizontalScrollBarMode(ScrollBarMode::kDisabled);
    SetBackgroundColor(ui::kColorSysSurface);
    SetUseContentsPreferredSize(true);
    SetContentsLayerType(ui::LAYER_NOT_DRAWN);
    auto list = std::make_unique<views::View>();
    list->SetUseDefaultFillLayout(false);
    list->GetViewAccessibility().SetRole(ax::mojom::Role::kListBox);
    list->GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_NAVIGATION));
    SetContents(std::move(list));
    scrolled_ = AddContentsScrolledCallback(base::BindRepeating(&SlideNavigationPane::Schedule, base::Unretained(this)));
    RegisterPostLayoutCallback(base::BindRepeating(
        [](SlideNavigationPane* pane, views::ScrollView*) { pane->Schedule(); }, base::Unretained(this)));
  }

  void RestorePaneWidth() {
    requested_width_ = OfficeSlidePaneWidth();
    PreferredSizeChanged();
  }

  void SavePaneWidth() { SetOfficeSlidePaneWidth(requested_width_); }

  void SetPaneWidth(int desired) {
    const int max_width = std::min(kMaxSlidePaneWidth, parent()->width() / 2);
    const int pane_width = std::clamp(desired, std::min(kMinSlidePaneWidth, max_width), max_width);
    if (requested_width_ == pane_width) return;
    requested_width_ = pane_width;
    PreferredSizeChanged();
  }

  gfx::Size CalculatePreferredSize(const views::SizeBounds& available) const override {
    return {std::min(requested_width_, available.width().value_or(2 * requested_width_) / 2), 0};
  }

  void Layout(PassKey) override {
    std::optional<double> anchor;
    if (count_ && width() > 0 && width() != measured_width_) {
      const double top_row = CurrentOffset().y() / double(row_height_);
      if (IsDrawn() && GetWidget() && !reveal_ && top_row > 0) {
        anchor = top_row;
        // Keep scroll offsets on the UI sequence until the compositor has
        // received the new content height and scroll limits.
        RegisterNextSuccessfulFramePostLayoutCallback(
            base::DoNothingWithBoundArgs(EnableScrollSynchronization()));
      }
      UpdateRowSize(width());
    }
    LayoutSuperclass<ScrollView>(this);
    if (anchor) {
      const int max_y = std::max(0, contents()->height() - GetVisibleRect().height());
      ScrollToOffset(gfx::PointF(0, std::clamp(*anchor * row_height_, 0.0, double(max_y))));
    }
  }

  void VisibilityChanged(views::View* starting_from, bool is_visible) override {
    ScrollView::VisibilityChanged(starting_from, is_visible);
    if (is_visible) Schedule();
  }

  void Reset() {
    menu_runner_.reset();
    menu_page_.reset();
    refresh_.Stop();
    rows_.clear();
    contents()->RemoveAllChildViews();
    count_ = 0;
    selected_.reset();
    contents()->SetPreferredSize(gfx::Size());
  }

  void Update(size_t count, size_t selected, gfx::Size paper, uint64_t revision, bool can_play) {
    can_play_ = can_play;
    if (!count || paper.IsEmpty()) return;
    if (count_ != count || paper_ != paper) {
      Reset();
      count_ = count;
      paper_ = paper;
      UpdateRowSize(width() > 0 ? width() : requested_width_);
    }
    if (revision_ != revision) {
      revision_ = revision;
      // Undo can update a slide other than the currently selected slide.
      for (auto& [index, row] : rows_) row.dirty = true;
    }
    if (selected_ != selected) {
      selected_ = selected;
      reveal_ = true;
    }
    Schedule();
  }

  bool OnKeyPressed(const ui::KeyEvent& event) override {
    if (selected_) {
      size_t next = *selected_;
      switch (event.key_code()) {
        case ui::VKEY_UP: next -= next > 0; break;
        case ui::VKEY_DOWN: next = std::min(next + 1, count_ - 1); break;
        case ui::VKEY_HOME: next = 0; break;
        case ui::VKEY_END: next = count_ - 1; break;
        default: return ScrollView::OnKeyPressed(event);
      }
      jump_.Run(next);
      return true;
    }
    return ScrollView::OnKeyPressed(event);
  }

 private:
  void ShowContextMenuForViewImpl(views::View* source, const gfx::Point& point,
                                  ui::mojom::MenuSourceType type) override {
    if (menu_runner_ && menu_runner_->IsRunning()) return;
    menu_page_.reset();
    if (source == this && type == ui::mojom::MenuSourceType::kKeyboard) {
      menu_page_ = selected_;
    } else {
      for (const auto& [index, row] : rows_) {
        if (row.button == source) { menu_page_ = index; break; }
      }
    }
    if (!menu_page_) return;
    menu_runner_ = std::make_unique<views::MenuRunner>(&menu_, views::MenuRunner::CONTEXT_MENU);
    menu_runner_->RunMenuAt(GetWidget(), nullptr, gfx::Rect(point, gfx::Size()),
                            views::MenuAnchorPosition::kTopLeft, type);
  }

  bool IsCommandIdEnabled(int id) const override { return can_play_ && menu_page_.has_value(); }
  void ExecuteCommand(int id, int flags) override {
    if (id == IDS_CROFFICE_PLAY_FROM_SLIDE && IsCommandIdEnabled(id)) play_.Run(*menu_page_);
  }

  void UpdateRowSize(int pane_width) {
    measured_width_ = pane_width;
    scale_ = SlideThumbnailScale(paper_, pane_width);
    row_height_ = gfx::ScaleToCeiledSize(paper_, scale_).height() + 12;
    contents()->SetPreferredSize(gfx::Size(1, base::saturated_cast<int>(count_ * row_height_)));
  }

  void Activate(size_t index) {
    RequestFocus();
    jump_.Run(index);
  }

  struct Row {
    raw_ptr<SlideThumbnailButton> button = nullptr;
    bool dirty = true;
  };
  void Schedule() {
    if (count_ && !refresh_.IsRunning())
      refresh_.Start(FROM_HERE, base::TimeDelta(), this, &SlideNavigationPane::Sync);
  }

  void Sync() {
    auto visible = GetVisibleRect();
    if (!IsDrawn() || visible.IsEmpty() || !count_) return;
    if (reveal_) {
      if (contents()->height() < static_cast<int>(*selected_ + 1) * row_height_) return;
      reveal_ = false;
      contents()->ScrollRectToVisible(gfx::Rect(0, *selected_ * row_height_, 1, row_height_));
      visible = GetVisibleRect();
    }
    const size_t first = std::max(0, visible.y()) / row_height_;
    const size_t end = std::min(count_, static_cast<size_t>((visible.bottom() - 1) / row_height_ + 1));
    for (auto it = rows_.begin(); it != rows_.end();) {
      if (it->first >= first && it->first < end) { ++it; continue; }
      auto* button = it->second.button.get();
      it = rows_.erase(it);
      contents()->RemoveChildViewT(button);
    }
    std::optional<size_t> next;
    size_t pending = 0;
    for (size_t index = first; index < end; ++index) {
      auto& row = rows_[index];
      if (!row.button) {
        row.button = contents()->AddChildView(std::make_unique<SlideThumbnailButton>(
            index, paper_, base::BindRepeating(&SlideNavigationPane::Activate, base::Unretained(this), index)));
        row.button->set_context_menu_controller(this);
      }
      row.button->FitPreview(measured_width_, scale_);
      row.button->SetBounds(0, index * row_height_, visible.width(), row_height_);
      row.button->SetCurrent(selected_ == index);
      if (row.dirty) {
        if (!next || index == selected_) next = index;
        ++pending;
      }
    }
    if (next) {
      auto& row = rows_.at(*next);
      row.button->SetSlide(render_.Run(*next));
      row.dirty = false;
    }
    if (pending > 1) Schedule();
  }

  base::RepeatingCallback<void(size_t)> jump_;
  Render render_;
  base::RepeatingCallback<void(size_t)> play_;
  ui::SimpleMenuModel menu_;
  std::unique_ptr<views::MenuRunner> menu_runner_;
  std::optional<size_t> menu_page_;
  bool can_play_ = false;
  std::map<size_t, Row> rows_;
  gfx::Size paper_;
  size_t count_ = 0;
  std::optional<size_t> selected_;
  int requested_width_ = kDefaultSlidePaneWidth;
  int measured_width_ = 0;
  int row_height_ = 1;
  double scale_ = 1;
  uint64_t revision_ = 0;
  bool reveal_ = false;
  base::CallbackListSubscription scrolled_;
  base::OneShotTimer refresh_;
};
BEGIN_METADATA(SlideNavigationPane)
END_METADATA

class SlidePaneDivider : public views::ResizeArea, public views::ResizeAreaDelegate {
  METADATA_HEADER(SlidePaneDivider, views::ResizeArea)
 public:
  explicit SlidePaneDivider(SlideNavigationPane* pane) : ResizeArea(this), pane_(pane) {
    SetPreferredSize(gfx::Size(6, 0));
    GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_NAVIGATION));
  }

  bool OnMousePressed(const ui::MouseEvent& event) override {
    if (!ResizeArea::OnMousePressed(event)) return false;
    if (event.GetClickCount() == 2 && pane_) {
      SetOfficeSlidePaneWidth(kDefaultSlidePaneWidth);
      static_cast<SlideNavigationPane*>(pane_.view())->RestorePaneWidth();
    }
    return true;
  }

  void OnResize(int amount, bool done) override {
    auto* pane = static_cast<SlideNavigationPane*>(pane_.view());
    if (!pane || (done && !start_width_)) return;
    if (!start_width_) start_width_ = pane->width();
    pane->SetPaneWidth(*start_width_ + amount);
    if (done) {
      pane->SavePaneWidth();
      start_width_.reset();
    }
    SchedulePaint();
  }

  void OnMouseCaptureLost() override {
    if (start_width_ && pane_)
      static_cast<SlideNavigationPane*>(pane_.view())->SavePaneWidth();
    start_width_.reset();
    ResizeArea::OnMouseCaptureLost();
    SchedulePaint();
  }

  void OnMouseEntered(const ui::MouseEvent&) override { SchedulePaint(); }
  void OnMouseExited(const ui::MouseEvent&) override { SchedulePaint(); }

  void OnPaintBackground(gfx::Canvas* canvas) override {
    const bool active = is_resizing() || IsMouseHovered();
    const int line = active ? 2 : 1;
    const auto color = active ? ui::kColorSysPrimary : ui::kColorSysDivider;
    canvas->FillRect(gfx::Rect((width() - line) / 2, 0, line, height()), GetColorProvider()->GetColor(color));
  }

 private:
  views::ViewTracker pane_;
  std::optional<int> start_width_;
};
BEGIN_METADATA(SlidePaneDivider)
END_METADATA

class WorksheetTabButton : public views::LabelButton {
  METADATA_HEADER(WorksheetTabButton, views::LabelButton)
 public:
  explicit WorksheetTabButton(PressedCallback callback) : LabelButton(std::move(callback)) {
    SetMinSize(gfx::Size(54, 30));
    SetMaxSize(gfx::Size(152, 30));
    SetElideBehavior(gfx::ELIDE_TAIL);
    SetRequestFocusOnPress(false);
    SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(3, 12)));
    SetAnimateOnStateChange(true);
    SetAnimationDuration(gfx::Animation::RichAnimationDuration(base::Milliseconds(120)));
    underline_.SetSlideDuration(gfx::Animation::RichAnimationDuration(base::Milliseconds(140)));
    GetViewAccessibility().SetRole(ax::mojom::Role::kTab);
  }
  ~WorksheetTabButton() override = default;

  void SetAppearance(std::optional<uint32_t> color, bool selected, bool animate = false) {
    color_ = color;
    ui::ColorVariant foreground = selected ? ui::kColorSysPrimary : ui::kColorSysOnSurfaceSecondary;
    if (color_ && !selected)
      foreground = color_utils::GetColorWithMaxContrast(SK_ColorBLACK | *color_);
    SetEnabledTextColors(foreground);
    GetViewAccessibility().SetIsSelected(selected);
    if (selected_ != selected) {
      selected_ = selected;
      if (selected && animate && !gfx::Animation::PrefersReducedMotion())
        underline_.Show();
      else
        underline_.Reset(selected ? 1.0 : 0.0);
    }
    SchedulePaint();
  }

 private:
  void OnPaintBackground(gfx::Canvas* canvas) override {
    const auto* colors = GetColorProvider();
    const SkColor surface = colors->GetColor(selected_ ? ui::kColorSysSurface : ui::kColorSysSurface2);
    const SkColor background = color_ && !selected_ ? SK_ColorBLACK | *color_ : surface;
    const float hover = gfx::Animation::PrefersReducedMotion() ? (GetState() == STATE_HOVERED ? 1.f : 0.f)
                                                               : hover_animation().GetCurrentValue();
    const float opacity = GetState() == STATE_PRESSED ? 0.18f : 0.08f * hover;
    canvas->FillRect(GetLocalBounds(), color_utils::AlphaBlend(
        color_utils::GetColorWithMaxContrast(background), background, opacity));
    if (selected_) {
      const int length = underline_.CurrentValueBetween(0, width());
      const SkColor stripe = color_ ? SK_ColorBLACK | *color_ : colors->GetColor(ui::kColorSysPrimary);
      canvas->FillRect(gfx::Rect((width() - length) / 2, height() - 2, length, 2), stripe);
    }
  }
  std::optional<uint32_t> color_;
  bool selected_ = false;
  gfx::SlideAnimation underline_{this};
};
BEGIN_METADATA(WorksheetTabButton)
END_METADATA

class AddWorksheetButton : public views::Button {
  METADATA_HEADER(AddWorksheetButton, views::Button)
 public:
  explicit AddWorksheetButton(PressedCallback callback) : Button(std::move(callback)) {
    SetPreferredSize(gfx::Size(32, 32));
    SetRequestFocusOnPress(false);
    SetAnimateOnStateChange(true);
    SetAnimationDuration(base::Milliseconds(120));
    press_.SetSlideDuration(base::Milliseconds(100));
    views::InstallCircleHighlightPathGenerator(this, gfx::Insets(3));
    const auto name = GetStringUTF16(IDS_CROFFICE_ADD_WORKSHEET);
    SetTooltipText(name);
    GetViewAccessibility().SetName(name);
  }

 private:
  void StateChanged(ButtonState old_state) override {
    Button::StateChanged(old_state);
    if (GetState() == STATE_PRESSED) press_.Reset(1);
    else if (old_state == STATE_PRESSED) press_.Hide();
  }

  void PaintButtonContents(gfx::Canvas* canvas) override {
    const auto* colors = GetColorProvider();
    const SkColor icon = colors->GetColor(GetEnabledInViewsSubtree() ? ui::kColorSysOnSurfaceSecondary :
                                                                     ui::kColorIconDisabled);
    const float hover = GetState() == STATE_PRESSED ? 1.f : hover_animation().GetCurrentValue();
    const float scale = 1.f - 0.06f * press_.GetCurrentValue();
    const gfx::PointF center = gfx::RectF(GetLocalBounds()).CenterPoint();
    cc::PaintFlags paint;
    paint.setAntiAlias(true);
    paint.setColor(color_utils::AlphaBlend(colors->GetColor(ui::kColorIcon),
        colors->GetColor(ui::kColorSysNeutralContainer), kAddButtonHoverOpacity * hover));
    canvas->DrawCircle(center, 13.f * scale, paint);
    paint.setColor(icon);
    paint.setStrokeWidth(1.5f * scale);
    paint.setStrokeCap(cc::PaintFlags::kRound_Cap);
    const float arm = 6.25f * scale;
    canvas->DrawLine(gfx::PointF(center.x() - arm, center.y()), gfx::PointF(center.x() + arm, center.y()), paint);
    canvas->DrawLine(gfx::PointF(center.x(), center.y() - arm), gfx::PointF(center.x(), center.y() + arm), paint);
  }

  gfx::SlideAnimation press_{this};
};
BEGIN_METADATA(AddWorksheetButton)
END_METADATA

class OfficeScrollBar : public libcr::OverlayScrollBar {
  METADATA_HEADER(OfficeScrollBar, libcr::OverlayScrollBar)
 public:
  explicit OfficeScrollBar(Orientation orientation) : OverlayScrollBar(orientation) {
    SetRoundedThumb(true);
    // The viewport already supplies the displayed offset each frame.
    GetThumb()->layer()->SetAnimator(ui::LayerAnimator::CreateDefaultAnimator());
  }
};

BEGIN_METADATA(OfficeScrollBar)
END_METADATA

// A playback surface owns static slide views. Editing controls stay in the editor.
class SlidePlayback : public views::View {
  METADATA_HEADER(SlidePlayback, views::View)
 public:
  explicit SlidePlayback(base::RepeatingCallback<void(int, bool)> advance) : advance_(std::move(advance)) {
    SetFocusBehavior(FocusBehavior::ALWAYS);
    SetBackground(views::CreateSolidBackground(SK_ColorBLACK));
    SetUseDefaultFillLayout(false);
  }
  void BeginSlide() { RestoreClip(); layers_.clear(); }
  void RegisterEntrance(views::View* view, int step, OfficeDocument::SlideEffect effect) {
    view->SetPaintToLayer();
    view->layer()->SetFillsBoundsOpaquely(false);
    view->layer()->SetOpacity(0);
    layers_.push_back({view, step, effect, view->GetCanProcessEventsWithinSubtree()});
  }
  void SetStep(int current, bool forward) {
    RestoreClip();
    int clip_duration = 0;
    for (const auto& [view, step, effect, interactive] : layers_) {
      auto* layer = view->layer();
      layer->GetAnimator()->StopAnimatingProperty(ui::LayerAnimationElement::OPACITY);
      layer->GetAnimator()->StopAnimatingProperty(ui::LayerAnimationElement::TRANSFORM);
      if (forward && current == step && effect.travel_ms && !children().empty()) {
        auto* slide = children().back().get();
        auto bounds = ConvertRectToTarget(view, slide, gfx::RectF(view->GetLocalBounds()));
        auto offset = [](int edge, float start, float end, int extent) {
          return edge < 0 ? -end : edge > 0 ? extent - start : 0.f;
        };
        const gfx::Point origin = ConvertPointToTarget(slide, view->parent(), gfx::Point());
        const gfx::Point start = ConvertPointToTarget(slide, view->parent(), gfx::Point(
            base::ClampRound(offset(effect.x_edge, bounds.x(), bounds.right(), page_.width())),
            base::ClampRound(offset(effect.y_edge, bounds.y(), bounds.bottom(), page_.height()))));
        const auto target = layer->GetTargetTransform();
        auto from = target;
        from.PostTranslate(start.x() - origin.x(), start.y() - origin.y());
        for (auto* owner = view->parent(); owner && owner != slide; owner = owner->parent()) {
          if (owner->layer() && owner->layer()->GetMasksToBounds()) {
            unclipped_.push_back(owner);
            owner->layer()->SetMasksToBounds(false);
          }
        }
        clip_duration = std::max(clip_duration, static_cast<int>(base::ClampAdd(effect.start_ms, effect.travel_ms)));
        layer->SetTransform(from);
        ui::ScopedLayerAnimationSettings move(layer->GetAnimator());
        if (effect.start_ms) {
          layer->GetAnimator()->SchedulePauseForProperties(base::Milliseconds(effect.start_ms), ui::LayerAnimationElement::TRANSFORM);
          move.SetPreemptionStrategy(ui::LayerAnimator::ENQUEUE_NEW_ANIMATION);
        }
        move.SetTransitionDuration(base::Milliseconds(effect.travel_ms));
        move.SetTweenType(gfx::Tween::LINEAR);
        layer->SetTransform(target);
      }
      if (forward && step == current && (effect.fade_ms || effect.start_ms)) {
        layer->SetOpacity(0);
        ui::ScopedLayerAnimationSettings animation(layer->GetAnimator());
        if (effect.start_ms) {
          layer->GetAnimator()->SchedulePauseForProperties(base::Milliseconds(effect.start_ms), ui::LayerAnimationElement::OPACITY);
          animation.SetPreemptionStrategy(ui::LayerAnimator::ENQUEUE_NEW_ANIMATION);
        }
        animation.SetTransitionDuration(base::Milliseconds(effect.fade_ms));
        animation.SetTweenType(gfx::Tween::LINEAR);
        layer->SetOpacity(1);
      } else {
        layer->SetOpacity(step <= current ? 1 : 0);
      }
      view->GetViewAccessibility().SetIsIgnored(step > current);
      view->SetCanProcessEventsWithinSubtree(interactive && step <= current);
    }
    if (!unclipped_.empty())
      clip_timer_.Start(FROM_HERE, base::Milliseconds(clip_duration), this, &SlidePlayback::RestoreClip);
  }
  void Show(std::unique_ptr<views::View> slide, gfx::Size page, OfficeDocument::SlideFade fade) {
    transition_timer_.Stop();
    RemoveOldSlide();
    if (!children().empty()) {
      auto* previous = children().front().get();
      previous->layer()->GetAnimator()->StopAnimatingProperty(ui::LayerAnimationElement::OPACITY);
      previous->GetViewAccessibility().SetIsIgnored(true);
      previous->SetCanProcessEventsWithinSubtree(false);
    }
    slide->SetPaintToLayer();
    slide->layer()->SetMasksToBounds(true);
    if (children().empty()) fade.through_black = false;
    if (!fade.duration_ms) RemoveAllChildViews();
    page_ = page;

    auto* active = AddChildView(std::move(slide));
    active->SetBoundsRect(gfx::Rect(page));
    Position();
    active->DeprecatedLayoutImmediately();
    if (fade.duration_ms) {
      const auto duration = base::Milliseconds(fade.duration_ms);
      const auto lead = fade.through_black ? duration / 2 : base::TimeDelta();
      if (fade.through_black) {
        auto* outgoing = children().front()->layer();
        ui::ScopedLayerAnimationSettings disappear(outgoing->GetAnimator());
        disappear.SetTransitionDuration(lead);
        disappear.SetTweenType(gfx::Tween::LINEAR);
        outgoing->SetOpacity(0);
      }
      auto* layer = active->layer();
      layer->SetOpacity(0);
      ui::ScopedLayerAnimationSettings animation(layer->GetAnimator());
      if (fade.through_black) {
        layer->GetAnimator()->SchedulePauseForProperties(lead, ui::LayerAnimationElement::OPACITY);
        animation.SetPreemptionStrategy(ui::LayerAnimator::ENQUEUE_NEW_ANIMATION);
      }
      animation.SetTransitionDuration(duration - lead);
      animation.SetTweenType(gfx::Tween::LINEAR);
      layer->SetOpacity(1);
      transition_timer_.Start(FROM_HERE, duration, this, &SlidePlayback::RemoveOldSlide);
    }
  }
  bool OnMousePressed(const ui::MouseEvent& event) override { return event.IsOnlyLeftMouseButton(); }
  void OnMouseReleased(const ui::MouseEvent& event) override { if (HitTestPoint(event.location())) advance_.Run(1, true); }
  void OnGestureEvent(ui::GestureEvent* event) override {
    if (event->type() != ui::EventType::kGestureTap) return;
    event->SetHandled();
    advance_.Run(1, true);
  }
  bool OnKeyPressed(const ui::KeyEvent& event) override {
    switch (event.key_code()) {
      case ui::VKEY_ESCAPE: advance_.Run(0, false); return true;
      case ui::VKEY_LEFT: case ui::VKEY_UP: case ui::VKEY_PRIOR: advance_.Run(-1, false); return true;
      case ui::VKEY_RIGHT: case ui::VKEY_DOWN: case ui::VKEY_NEXT:
      case ui::VKEY_SPACE: case ui::VKEY_RETURN: advance_.Run(1, false); return true;
      default: return false;
    }
  }
  void OnBoundsChanged(const gfx::Rect&) override { Position(); }
 private:
  void Position() {
    if (children().empty() || page_.IsEmpty() || GetLocalBounds().IsEmpty()) return;
    const float scale = std::min(float(width()) / page_.width(), float(height()) / page_.height());
    for (const auto& child : children()) {
      child->SetBounds((width() - base::ClampRound(scale * page_.width())) / 2,
                       (height() - base::ClampRound(scale * page_.height())) / 2, page_.width(), page_.height());
      child->SetTransform(gfx::Transform::MakeScale(scale));
    }
  }
  void RemoveOldSlide() {
    if (children().size() == 2) RemoveChildViewT(children().front().get());
  }
  void RestoreClip() {
    clip_timer_.Stop();
    for (const auto& owner : unclipped_) owner->layer()->SetMasksToBounds(true);
    unclipped_.clear();
  }
  base::OneShotTimer transition_timer_, clip_timer_;
  std::vector<raw_ptr<views::View>> unclipped_;
  struct Entrance { raw_ptr<views::View> view; int step; OfficeDocument::SlideEffect effect; bool interactive; };
  std::vector<Entrance> layers_;
  base::RepeatingCallback<void(int, bool)> advance_;
  gfx::Size page_;
};
BEGIN_METADATA(SlidePlayback)
END_METADATA

class EditorView : public OfficeEditor,
                     public views::FocusChangeListener,
                     public views::TextfieldController,
                     public ui::SelectFileDialog::Listener,
                     public views::SliderListener {
  METADATA_HEADER(EditorView, OfficeEditor)
 public:
  explicit EditorView(EditorHost& host) : host_(host), icon_(DocumentIcon({})) {
    AddAccelerator(ui::Accelerator(ui::VKEY_F5, ui::EF_NONE));
    AddAccelerator(ui::Accelerator(ui::VKEY_F5, ui::EF_SHIFT_DOWN));
    SetBackground(views::CreateSolidBackground(ui::kColorPrimaryBackground));
    auto* layout = SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kVertical));
    context_ = AddRow(this);
    context_->SetBackground(views::CreateSolidBackground(ui::kColorSysSurface));
    writer_scroll_ = context_->AddChildView(std::make_unique<views::ScrollView>(
        views::ScrollView::ScrollWithLayers::kEnabled));
    writer_scroll_->SetHorizontalScrollBarMode(views::ScrollView::ScrollBarMode::kHiddenButEnabled);
    writer_scroll_->SetVerticalScrollBarMode(views::ScrollView::ScrollBarMode::kDisabled);
    writer_scroll_->SetTreatAllScrollEventsAsHorizontal(true);
    writer_scroll_->SetUseContentsPreferredSize(true);
    writer_scroll_->ClipHeightTo(28, 28);
    writer_scroll_->SetBackgroundColor(ui::kColorSysSurface);
    static_cast<views::BoxLayout*>(context_->GetLayoutManager())->SetFlexForView(writer_scroll_, 1);
    writer_tools_ = writer_scroll_->SetContents(CreateWriterToolbar(
        base::BindRepeating(&EditorView::Format, weak_.GetWeakPtr()),
        base::BindRepeating(&EditorView::Align, weak_.GetWeakPtr()),
        base::BindRepeating(&EditorView::ApplyStyle, weak_.GetWeakPtr()),
        base::BindRepeating(&EditorView::AdjustParagraph, weak_.GetWeakPtr())));
    context_->GetViewAccessibility().SetRole(ax::mojom::Role::kToolbar);
    sheet_tools_ = context_->AddChildView(std::make_unique<SheetToolbar>(
        base::BindRepeating(&EditorView::EditFormulaBar, weak_.GetWeakPtr()),
        base::BindRepeating(&EditorView::FinishFormulaBar, weak_.GetWeakPtr()),
        base::BindRepeating(&EditorView::ExecuteCommand, weak_.GetWeakPtr(), IDS_CROFFICE_RECALCULATE),
        base::BindRepeating(&EditorView::QueueTrackResize, weak_.GetWeakPtr()),
        base::BindRepeating(&EditorView::FormatSheetCell, weak_.GetWeakPtr())));
    static_cast<views::BoxLayout*>(context_->GetLayoutManager())->SetFlexForView(sheet_tools_, 1);
    shape_palette_ = AddToolbarPalette(context_, IDS_CROFFICE_SHAPE_FILL, 0,
        base::BindRepeating(&EditorView::ApplyShapeFill, weak_.GetWeakPtr()));
    navigator_ = AddOfficeAction(context_, IDS_CROFFICE_NAVIGATION,
        base::BindRepeating(&EditorView::ToggleNavigation, weak_.GetWeakPtr()));
    previous_ = AddOfficeAction(context_, IDS_CROFFICE_PREVIOUS,
        base::BindRepeating(&EditorView::Previous, weak_.GetWeakPtr()));
    next_ = AddOfficeAction(context_, IDS_CROFFICE_NEXT,
        base::BindRepeating(&EditorView::Next, weak_.GetWeakPtr()));
    notice_ = AddRow(this);
    status_ = notice_->AddChildView(std::make_unique<views::Label>());
    status_->SetMultiLine(true);
    static_cast<views::BoxLayout*>(notice_->GetLayoutManager())->SetFlexForView(status_, 1);
    cell_prompt_ = notice_->AddChildView(std::make_unique<views::Label>());
    cell_prompt_->SetMultiLine(true);
    static_cast<views::BoxLayout*>(notice_->GetLayoutManager())->SetFlexForView(cell_prompt_, 1);
    save_notice_ = Button(notice_, IDS_CROFFICE_SAVE, &EditorView::Save);
    discard_ = Button(notice_, IDS_CROFFICE_DISCARD, &EditorView::Discard);
    keep_value_ = Button(notice_, IDS_CROFFICE_KEEP_VALUE, &EditorView::AcceptCell);
    revert_value_ = Button(notice_, IDS_CROFFICE_CANCEL, &EditorView::CancelCell);
    cancel_ = Button(notice_, IDS_CROFFICE_CANCEL, &EditorView::CancelPending);

    workspace_ = AddChildView(std::make_unique<views::View>());
    auto* workspace_layout = workspace_->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kHorizontal));
    pane_ = workspace_->AddChildView(std::make_unique<NavigationPane>(
        base::BindRepeating(&EditorView::Jump, weak_.GetWeakPtr())));
    slide_pane_ = workspace_->AddChildView(std::make_unique<SlideNavigationPane>(
        base::BindRepeating(&EditorView::Jump, weak_.GetWeakPtr()),
        base::BindRepeating(&EditorView::CreateThumbnail, base::Unretained(this)),
        base::BindRepeating(&EditorView::PlayFromThumbnail, weak_.GetWeakPtr())));
    slide_pane_->SetVerticalScrollBar(
        std::make_unique<OfficeScrollBar>(views::ScrollBar::Orientation::kVertical));
    slide_divider_ = workspace_->AddChildView(std::make_unique<SlidePaneDivider>(slide_pane_));
    scroll_ = workspace_->AddChildView(std::make_unique<views::ScrollView>(
        views::ScrollView::ScrollWithLayers::kEnabled));
    // BoxLayout gives the viewport the remaining window space. Only the
    // scrollable contents should contribute the full document dimensions.
    scroll_->SetPreferredSize(gfx::Size());
    scroll_->SetUseContentsPreferredSize(true);
    scroll_->SetBackgroundColor(ui::kColorSubtleEmphasisBackground);
    scroll_->SetVerticalScrollBar(std::make_unique<OfficeScrollBar>(views::ScrollBar::Orientation::kVertical));
    scroll_->SetHorizontalScrollBar(std::make_unique<OfficeScrollBar>(views::ScrollBar::Orientation::kHorizontal));
    scroll_subscription_ = scroll_->AddContentsScrolledCallback(
        base::BindRepeating(&EditorView::OnContentsScrolled, weak_.GetWeakPtr()));
    scroll_->RegisterPostLayoutCallback(base::BindRepeating(
        [](base::WeakPtr<EditorView> window, views::ScrollView*) {
          if (window) {
            window->UpdateSheetScrollBar();
            window->ScheduleWordViewport();
          }
        }, weak_.GetWeakPtr()));
    workspace_layout->SetFlexForView(scroll_, 1);
    layout->SetFlexForView(workspace_, 1);
    start_ = AddChildView(std::make_unique<views::View>());
    auto* start_layout = start_->SetLayoutManager(std::make_unique<views::BoxLayout>(
        Orientation::kHorizontal, gfx::Insets(), 12));
    start_layout->set_main_axis_alignment(views::LayoutAlignment::kCenter);
    start_layout->set_cross_axis_alignment(views::LayoutAlignment::kCenter);
    new_ = Button(start_, IDS_CROFFICE_NEW, &EditorView::NewDocument);
    open_ = Button(start_, IDS_CROFFICE_OPEN, &EditorView::ChooseOpen);
    open_->SetStyle(ui::ButtonStyle::kProminent);
    layout->SetFlexForView(start_, 1);

    sheets_ = AddChildView(std::make_unique<views::View>());
    sheets_->SetBackground(views::CreateSolidBackground(ui::kColorSysSurface2));
    sheets_->SetLayoutManager(std::make_unique<views::FlexLayout>())
        ->SetOrientation(views::LayoutOrientation::kHorizontal)
        .SetCrossAxisAlignment(views::LayoutAlignment::kCenter);
    sheet_tab_scroll_ = sheets_->AddChildView(std::make_unique<views::ScrollView>());
    sheet_tab_scroll_->SetProperty(views::kFlexBehaviorKey, views::FlexSpecification(
        views::LayoutOrientation::kHorizontal, views::MinimumFlexSizeRule::kScaleToZero));
    sheet_tab_scroll_->SetHorizontalScrollBarMode(views::ScrollView::ScrollBarMode::kHiddenButEnabled);
    sheet_tab_scroll_->SetVerticalScrollBarMode(views::ScrollView::ScrollBarMode::kDisabled);
    sheet_tab_scroll_->SetDrawOverflowIndicator(false);
    sheet_tab_scroll_->SetBackgroundColor(ui::kColorSysSurface2);
    sheet_tab_scroll_->RegisterPostLayoutCallback(base::BindRepeating(
        [](base::WeakPtr<EditorView> editor, views::ScrollView*) {
          if (editor) editor->RevealSelectedSheetTab();
        }, weak_.GetWeakPtr()));
    sheet_tabs_ = sheet_tab_scroll_->SetContents(std::make_unique<views::View>());
    sheet_tabs_->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kHorizontal));
    sheet_tabs_->GetViewAccessibility().SetRole(ax::mojom::Role::kTabList);
    add_sheet_ = sheets_->AddChildView(std::make_unique<AddWorksheetButton>(
        base::BindRepeating(&EditorView::AddWorksheet, weak_.GetWeakPtr())));
    add_sheet_->SetProperty(views::kMarginsKey, gfx::Insets::TLBR(0, 6, 0, 0));
    footer_ = AddRow(this);
    footer_->SetBorder(views::CreateSolidSidedBorder(gfx::Insets::TLBR(1, 0, 0, 0), ui::kColorSysNeutralOutline));
    footer_->SetBackground(views::CreateSolidBackground(ui::kColorSysSurface2));
    position_ = footer_->AddChildView(std::make_unique<views::Label>());
    position_->SetMaximumWidthSingleLine(240);
    position_->SetElideBehavior(gfx::ELIDE_MIDDLE);
    auto* divider = footer_->AddChildView(std::make_unique<views::Separator>());
    divider->SetOrientation(views::Separator::Orientation::kVertical);
    state_ = footer_->AddChildView(std::make_unique<views::Label>());
    state_->SetEnabledColor(ui::kColorSysOnSurfaceSecondary);
    auto* spacer = footer_->AddChildView(std::make_unique<views::View>());
    static_cast<views::BoxLayout*>(footer_->GetLayoutManager())->SetFlexForView(spacer, 1);
    ai_button_ = Button(footer_, IDS_CROFFICE_AI_COMMAND, &EditorView::OpenAiCommand);
    ai_button_->SetRequestFocusOnPress(false);
    minus_ = ZoomButton(IDS_CROFFICE_ZOOM_OUT, kRemoveIcon, -10);
    slider_ = footer_->AddChildView(std::make_unique<views::Slider>(this));
    slider_->SetPreferredSize(gfx::Size(100, 24));
    slider_->GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_ZOOM));
    plus_ = ZoomButton(IDS_CROFFICE_ZOOM_IN, kAddIcon, 10);
    fit_slide_button_ = footer_->AddChildView(views::CreateVectorToggleImageButton(
        base::BindRepeating(&EditorView::ToggleSlideFit, weak_.GetWeakPtr())));
    views::SetImageFromVectorIconWithColor(fit_slide_button_, kZoomOutMapIcon, 16,
                                         {ui::kColorIcon, ui::kColorIconDisabled});
    views::SetToggledImageFromVectorIconWithColor(fit_slide_button_, kZoomOutMapIcon, 16,
                                                {ui::kColorSysPrimary, ui::kColorIconDisabled});
    fit_slide_button_->SetPreferredSize(gfx::Size(24, 24));
    fit_slide_button_->SetRequestFocusOnPress(false);
    fit_slide_button_->SetTooltipText(GetStringUTF16(IDS_CROFFICE_FIT_SLIDE));
    fit_slide_button_->GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_FIT_SLIDE));
    zoom_ = Button(footer_, IDS_CROFFICE_ACTUAL_SIZE, &EditorView::ActualSize);
    zoom_->SetTooltipText(GetStringUTF16(IDS_CROFFICE_ACTUAL_SIZE));
    zoom_->GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_ACTUAL_SIZE));
    UpdateControls();
  }

  ~EditorView() override {
    CancelAiCommand();
    StopPlayback();
    focus_observation_.Reset();
    weak_.InvalidateWeakPtrs();
    if (picker_) picker_->ListenerDestroyed();
    scroll_subscription_ = {};
    slide_pane_->Reset();
    slide_markers_.clear();
    selected_shape_.reset();
    slide_frames_.clear();
    slide_hosts_.clear();
    fragments_.clear();
    fields_.clear();
    live_pages_.clear();
    grid_ = nullptr;
    scaled_sheet_ = nullptr;
    scroll_->SetContents(nullptr);
  }

  void Load(base::FilePath path) override {
    if (busy_ || !FinishComposition())
      return;
    contents_undo_.clear();
    contents_redo_.clear();
    CancelAiCommand();
    ++script_epoch_;
    ++opening_generation_;
    viewport_in_flight_ = false;
    wanted_viewport_.reset();
    path_ = path;
    busy_ = true;
    pagination_timer_.Stop();
    Message(IDS_CROFFICE_OPENING);
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
        base::BindOnce(&OfficeDocument::Open, std::move(path), height() > 0 ? height() : 740,
            base::BindPostTaskToCurrentDefault(base::BindOnce(&EditorView::Loaded, weak_.GetWeakPtr()))),
        base::BindOnce(&EditorView::Loaded, weak_.GetWeakPtr()));
  }

 private:
  bool AcceleratorPressed(const ui::Accelerator& key) override {
    if (key.key_code() != ui::VKEY_F5) return false;
    return key.IsShiftDown() ? StartPlayback(page_) : StartPlayback();
  }
  void PlayFromThumbnail(size_t page) { StartPlayback(page, true); }

  bool StartPlayback(std::optional<size_t> start = {}, bool include_hidden_start = false) {
    if (!IsDrawn() || !IsCommandIdEnabled(IDS_CROFFICE_SLIDE_SHOW) || !FinishComposition()) return false;
    const bool already_playing = playback_window_ && !playback_window_->IsClosed();
    if (already_playing && !include_hidden_start) {
      playback_window_->Activate();
      return true;
    }
    std::vector<size_t> sequence;
    auto append = [&](size_t page) {
      if ((include_hidden_start && start == page) || !document_->hidden_slides.contains(pages_[page].section))
        sequence.push_back(page);
    };
    if (document_->slide_show_order) {
      std::map<size_t, size_t> page_by_section;
      for (size_t i = 0; i < pages_.size(); ++i) page_by_section.emplace(pages_[i].section, i);
      for (size_t section : *document_->slide_show_order) {
        auto it = page_by_section.find(section);
        if (it != page_by_section.end()) append(it->second);
      }
    } else {
      for (size_t page = 0; page < pages_.size(); ++page) append(page);
    }
    if (sequence.empty()) return false;
    auto first = start ? std::ranges::find(sequence, *start) : sequence.begin();
    if (start && first == sequence.end() && !document_->slide_show_order)
      first = std::ranges::lower_bound(sequence, *start);
    if (first == sequence.end() && !document_->slide_show_order) return false;
    playback_index_ = first == sequence.end() ? 0 : first - sequence.begin();
    playback_order_ = std::move(sequence);
    const size_t page = playback_order_[playback_index_];
    playback_previous_.reset();
    playback_page_ = page;
    playback_step_ = 0;
    if (already_playing) {
      ShowPlayback();
      playback_window_->Activate();
      return true;
    }
    playback_window_ = std::make_unique<views::Widget>();
    views::Widget::InitParams params(views::Widget::InitParams::CLIENT_OWNS_WIDGET, views::Widget::InitParams::TYPE_WINDOW_FRAMELESS);
    params.name = "crOfficeSlideShow";
    params.wayland_app_id = "crOffice";
    params.wm_class_name = params.wm_class_class = "crOffice";
    params.opacity = views::Widget::InitParams::WindowOpacity::kOpaque;
    params.bounds = GetWidget()->GetWindowBoundsInScreen();
    playback_window_->Init(std::move(params));
    auto* surface = playback_window_->SetContentsView(std::make_unique<SlidePlayback>(
        base::BindRepeating(&EditorView::AdvancePlayback, weak_.GetWeakPtr())));
    playback_surface_.SetView(surface);
    surface->GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_SLIDE_SHOW));
    playback_window_->SetFullscreen(true);
    ShowPlayback();
    playback_window_->Show();
    surface->RequestFocus();
    return true;
  }
  void StopPlayback() {
    slide_advance_timer_.Stop();
    playback_window_.reset();
  }
  void ClosePlaybackAfterEvent() {
    slide_advance_timer_.Stop();
    // The widget dispatching this event owns the playback view.
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE,
        base::BindOnce(&EditorView::StopPlayback, weak_.GetWeakPtr()));
  }
  void AdvancePlayback(int direction, bool pointer) {
    if (!playback_window_ || playback_window_->IsClosed()) return;
    if (!direction) { ClosePlaybackAfterEvent(); return; }
    auto steps = [&] {
      auto it = document_->slide_builds.find(pages_[playback_page_].section);
      return !document_->show_animations || it == document_->slide_builds.end() ? 0 : it->second.steps;
    };
    if (direction > 0 && playback_step_ < steps()) ++playback_step_;
    else if (direction < 0 && playback_step_ > 0) --playback_step_;
    else {
      if (pointer && document_->slides_without_click_advance.contains(pages_[playback_page_].section)) return;
      if (direction < 0) {
        if (!playback_index_) return;
        --playback_index_;
      } else if (playback_index_ + 1 < playback_order_.size()) ++playback_index_;
      else {
        if (!document_->loop_slides) { ClosePlaybackAfterEvent(); return; }
        playback_index_ = 0;
      }
      const auto next = playback_order_[playback_index_];
      const auto transition_page = direction > 0 ? next : playback_page_;
      playback_previous_ = playback_page_;
      playback_page_ = next;
      playback_step_ = direction > 0 ? 0 : steps();
      ShowPlayback(direction > 0, transition_page);
      return;
    }
    views::AsViewClass<SlidePlayback>(playback_surface_.view())->SetStep(playback_step_, direction > 0);
    ScheduleSlideAdvance(direction > 0, 0);
  }
  void ShowPlayback(bool forward = true, std::optional<size_t> transition_page = {}) {
    const auto it = document_->slide_fades.find(pages_[transition_page.value_or(playback_page_)].section);
    const auto fade = it == document_->slide_fades.end() ? OfficeDocument::SlideFade{} : it->second;
    auto* surface = views::AsViewClass<SlidePlayback>(playback_surface_.view());
    surface->BeginSlide();
    auto slide = CreateSlide(*document_, pages_[playback_page_], true, true);
    surface->Show(std::move(slide), {document_->paper_width, document_->paper_height}, fade);
    surface->SetStep(playback_step_, forward);
    ScheduleSlideAdvance(forward, fade.duration_ms);
  }
  void ScheduleSlideAdvance(bool forward, int transition_ms) {
    slide_advance_timer_.Stop();
    if (!document_->use_slide_timings) return;
    const auto section = pages_[playback_page_].section;
    auto delay = document_->slide_advance_ms.find(section);
    if (delay == document_->slide_advance_ms.end()) return;
    int64_t effect_ms = 0;
    auto build = document_->slide_builds.find(section);
    if (document_->show_animations && build != document_->slide_builds.end()) {
      if (playback_step_ < build->second.steps) return;
      if (forward) for (const auto& entrance : build->second.entrances) {
        if (entrance.step == playback_step_)
          effect_ms = std::max(effect_ms, int64_t{entrance.effect.start_ms} +
              std::max(entrance.effect.fade_ms, entrance.effect.travel_ms));
      }
    }
    slide_advance_timer_.Start(FROM_HERE, base::Milliseconds(std::max<int64_t>(16,
        delay->second + std::max<int64_t>(effect_ms, transition_ms))),
        base::BindOnce(&EditorView::AdvancePlayback, weak_.GetWeakPtr(), 1, false));
  }
  void MaskEntrance(views::View* view, size_t section, int shape, int paragraph, bool playing) {
    if (!playing || !document_->show_animations) return;
    auto it = document_->slide_builds.find(section);
    if (it == document_->slide_builds.end()) return;
    int step = INT_MAX;
    OfficeDocument::SlideEffect animation;
    for (const auto& effect : it->second.entrances) {
      const bool matches = paragraph == OfficeDocument::kShapeBackground ?
          effect.first_paragraph == OfficeDocument::kWholeShape || effect.first_paragraph == OfficeDocument::kShapeBackground :
          paragraph == OfficeDocument::kWholeShape ? effect.first_paragraph == OfficeDocument::kWholeShape :
          effect.first_paragraph >= 0 && paragraph >= effect.first_paragraph && paragraph <= effect.last_paragraph;
      if (effect.shape == shape && matches && effect.step <= step) {
        animation = effect.effect;
        step = effect.step;
      }
    }
    if (step != INT_MAX && (step > 0 || animation.fade_ms || animation.travel_ms || animation.start_ms)) {
      // Keep a hidden paragraph's line box in the layout until its click.
      views::AsViewClass<SlidePlayback>(playback_surface_.view())->RegisterEntrance(view, step, animation);
    }
  }
  void AddedToWidget() override {
    OfficeEditor::AddedToWidget();
    if (auto* manager = GetFocusManager()) focus_observation_.Observe(manager);
  }
  void RemovedFromWidget() override {
    focus_observation_.Reset();
    OfficeEditor::RemovedFromWidget();
  }
  void OnFocusManagerDestroying(views::FocusManager*) override {
    focus_observation_.Reset();
  }
  void OnWillChangeFocus(views::View* before, views::View* now) override {
    if (draft_ && before != now && !sheet_tools_->IsFormulaAction(now) &&
        (before == ActiveField() || before == sheet_tools_->input() ||
         (sheet_tools_->IsFormulaAction(before) && now != sheet_tools_->input()))) CommitCell();
  }
  const base::FilePath& path() const override { return path_; }
  const base::FilePath& save_destination() const override { return save_destination_; }
  bool IsWordDocument() const override { return document_ && document_->format == "docx"; }
  bool IsStartPage() const override { return !document_ && !busy_; }
  const ui::ImageModel& icon() const override { return icon_; }
  std::u16string TabTitle() const override {
    std::u16string title = path_.empty()
        ? (document_ ? GetStringUTF16(IDS_CROFFICE_UNTITLED) : u"crOffice")
        : path_.BaseName().LossyDisplayName();
    return document_ && (document_->dirty() || !length_drafts_.empty() || draft_) ? u"* " + title : title;
  }
  bool ScrollWorksheet(const ui::ScrollEvent& event) override {
    if (!grid_ || !scroll_->IsDrawn() || !scroll_->contents() ||
        event.IsControlDown() || event.IsAltDown()) return false;
    gfx::Point point = event.location();
    views::View::ConvertPointFromWidget(scroll_, &point);
    return scroll_->HitTestPoint(point) && grid_->ScrollTouchpad(event);
  }
  void LeaveTab() override {
    StopPlayback();
    if (grid_) grid_->StopTouchpad();
    if (ai_request_) {
      CancelAiCommand();
      UpdateControls();
    }
    ++script_epoch_;
    FinishComposition();
    if (reflow_pending_) {
      reflow_timer_.Stop();
      Reflow();
    }
    if (auto* field = ActiveField()) {
      resume_focus_ = field->HasFocus();
      selection_ = field->DocumentSelectionModel();
    } else {
      resume_focus_ = false;
    }
    pagination_timer_.Stop();
    saved_offset_ = scroll_->CurrentOffset();
    SetVisible(false);
  }
  void EnterTab() override {
    SetVisible(true);
    if (GetWidget()) {
      parent()->DeprecatedLayoutImmediately();
      if (resume_focus_) {
        if (auto* field = ActiveField()) {
          field->RequestFocus();
          field->RestoreDocumentSelection(selection_);
        }
      }
      if (scroll_->contents()) scroll_->ScrollToOffset(fit_slide_ ? gfx::PointF() : saved_offset_);
      RevealOpeningCell();
      if (opening_layout_) SchedulePagination();
      ScheduleWordViewport();
    }
  }
  void SetToolsVisible(bool visible) override {
    tools_visible_ = visible;
    context_->SetVisible(visible && document_);
  }

  views::View* AddRow(views::View* parent) {
    auto* row = parent->AddChildView(std::make_unique<views::View>());
    row->SetLayoutManager(std::make_unique<views::BoxLayout>(
        Orientation::kHorizontal, gfx::Insets::VH(3, 10), 4));
    return row;
  }

  views::MdTextButton* Button(views::View* parent, int message,
                              void (EditorView::*method)()) {
    auto* button = parent->AddChildView(std::make_unique<views::MdTextButton>(
        base::BindRepeating(method, base::Unretained(this)), gfx::RemoveAccelerator(GetStringUTF16(message))));
    button->SetStyle(ui::ButtonStyle::kText);
    button->SetCornerRadius(6);
    return button;
  }

  bool IsCommandIdEnabled(int id) const override {
    if (confirm_cell_) return false;
    const bool ready = !busy_ && !picker_;
    const bool editing = document_ && (!busy_ || saving_) && !close_pending_;
    auto* field = ActiveField();
    auto* clipboard = ClipboardTarget();
    switch (id) {
      case IDS_CROFFICE_INSERT_TABLE: return editing && !script_running_ && field && !field->GetReadOnly() &&
          document_->CanInsertTable(field->index, 1, 1);
      case IDS_CROFFICE_RUN_SCRIPT: return ready && !close_pending_ && !script_running_ && document_ &&
          !pages_.empty() && (document_->format == "xlsx" || (document_->format == "docx" && field));
      case IDS_CROFFICE_NEW:
      case IDS_CROFFICE_OPEN: return !picker_ && !close_pending_;
      case IDS_CROFFICE_SAVE: return ready && document_ && (document_->dirty() || document_->HasUnsavedSheetSelection() || ChangedWorkbookTabs() != saved_workbook_tabs_ || !length_drafts_.empty() || draft_ || path_.empty());
      case IDS_CROFFICE_SAVE_AS: return ready && document_;
      case IDS_CROFFICE_FILL_FORMS: return ready && !close_pending_ && !script_running_ && document_ &&
          document_->can_change_forms_protection && (document_->filling_forms || !document_->checkboxes.empty());
      case IDS_CROFFICE_ACCEPT_FORMATTING:
      case IDS_CROFFICE_REJECT_FORMATTING: return ready && document_ && document_->can_review_run_formatting &&
          !close_pending_ && !script_running_;
      case IDS_CROFFICE_ACCEPT_PARAGRAPH_FORMAT:
      case IDS_CROFFICE_REJECT_PARAGRAPH_FORMAT: return ready && document_ && document_->can_review_paragraph_formatting &&
          !close_pending_ && !script_running_;
      case IDS_CROFFICE_ACCEPT_INSERTIONS:
      case IDS_CROFFICE_REJECT_INSERTIONS: return ready && document_ && document_->can_review_insertions &&
          !close_pending_ && !script_running_;
      case IDS_CROFFICE_ACCEPT_DELETIONS:
      case IDS_CROFFICE_REJECT_DELETIONS: return ready && document_ && document_->can_review_deletions &&
          !close_pending_ && !script_running_;
      case IDS_CROFFICE_UPDATE_TOC:
      case IDS_CROFFICE_UPDATE_TOC_PAGES: return ready && document_ && document_->can_update_contents &&
          !close_pending_ && !script_running_ && !pages_.empty();
      case IDS_CROFFICE_RECALCULATE: return ready && document_ && document_->format == "xlsx" &&
          !close_pending_ && !std::ranges::all_of(document_->sheet_locked, [](bool locked) { return locked; });
      case IDS_CROFFICE_APPEND_TABLE_ROW: return ready && !close_pending_ && !script_running_ && grid_ &&
          grid_->selected_address() && document_->TableToExtend(pages_[page_].section, *grid_->selected_address());
      case IDS_CROFFICE_SPEAKER_NOTES: return ready && document_ && page_ < pages_.size() &&
          document_->speaker_notes.contains(pages_[page_].section);
      case IDS_CROFFICE_NAVIGATION: return document_ && document_->format != "xlsx";
      case IDS_CROFFICE_SHOW_CROP_MARKS:
      case IDS_CROFFICE_SLIDE_SHOW: return ready && !close_pending_ && !script_running_ && document_ && document_->format == "pptx" && !pages_.empty();
      case IDS_CROFFICE_FIT_WIDTH: return document_ && document_->format == "docx";
      case IDS_CROFFICE_ACTUAL_SIZE: return document_ != nullptr;
      case IDS_CROFFICE_UNDO: return editing && (document_->can_undo() || (!saving_ && !contents_undo_.empty()));
      case IDS_CROFFICE_REDO: return editing && (document_->can_redo() || (!saving_ && CanRedoContents()));
      case IDS_APP_CUT: return editing && clipboard && clipboard->IsTextEditCommandEnabled(ui::TextEditCommand::CUT);
      case IDS_APP_COPY: return editing && clipboard && clipboard->IsTextEditCommandEnabled(ui::TextEditCommand::COPY);
      case IDS_APP_PASTE: return editing && clipboard && clipboard->IsTextEditCommandEnabled(ui::TextEditCommand::PASTE);
      default: return false;
    }
  }
  bool IsViewCommandChecked(int id) const override {
    if (id == IDS_CROFFICE_FILL_FORMS) return document_ && document_->filling_forms;
    if (id == IDS_CROFFICE_NAVIGATION) return IsCommandIdEnabled(id) && show_pane_;
    if (id == IDS_CROFFICE_SHOW_CROP_MARKS) return IsCommandIdEnabled(id) && ShowOfficeCropMarks();
    return id == IDS_CROFFICE_FIT_WIDTH && IsCommandIdEnabled(id) && fit_width_;
  }
  void ExecuteCommand(int id) override {
    if (id == IDS_CROFFICE_SAVE && saving_) { save_again_ = true; return; }
    if (!IsCommandIdEnabled(id)) return;
    switch (id) {
      case IDS_CROFFICE_APPEND_TABLE_ROW: {
        if (!FinishComposition() || !grid_ || !grid_->selected_address()) break;
        DocumentEdits action;
        action.extend_table = std::pair{pages_[page_].section, *grid_->selected_address()};
        ApplyPackageAction(std::move(action), IDS_CROFFICE_EXTEND_TABLE_FAILED);
        break;
      }
      case IDS_CROFFICE_SPEAKER_NOTES: {
        ui::DialogModel::Builder dialog;
        dialog.SetTitle(GetStringUTF16(IDS_CROFFICE_SPEAKER_NOTES)).OverrideShowCloseButton(true);
        dialog.AddParagraph(ui::DialogModelLabel(document_->speaker_notes.at(pages_[page_].section)));
        auto modal = views::BubbleDialogModelHost::CreateModal(dialog.Build(), ui::mojom::ModalType::kWindow);
        views::DialogDelegate::CreateDialogWidget(std::move(modal), GetWidget()->GetNativeWindow(), GetWidget()->GetNativeView())->Show();
        break;
      }
      case IDS_CROFFICE_INSERT_TABLE: ChooseTable(); break;
      case IDS_CROFFICE_RUN_SCRIPT: ChooseScript(); break;
      case IDS_CROFFICE_NEW: NewDocument(); break;
      case IDS_CROFFICE_OPEN: ChooseOpen(); break;
      case IDS_CROFFICE_SAVE: Save(); break;
      case IDS_CROFFICE_SAVE_AS: ChooseSave(); break;
      case IDS_CROFFICE_FILL_FORMS: {
        if (!FinishComposition()) return;
        DocumentEdits action;
        action.forms_protection = !document_->filling_forms;
        ApplyPackageAction(std::move(action), IDS_CROFFICE_FORM_FAILED);
        break;
      }
      case IDS_CROFFICE_UPDATE_TOC:
      case IDS_CROFFICE_UPDATE_TOC_PAGES: UpdateContents(id == IDS_CROFFICE_UPDATE_TOC); break;
      case IDS_CROFFICE_ACCEPT_FORMATTING:
      case IDS_CROFFICE_REJECT_FORMATTING: {
        if (!FinishComposition()) break;
        DocumentEdits action;
        action.accept_run_formatting = id == IDS_CROFFICE_ACCEPT_FORMATTING;
        ApplyPackageAction(std::move(action), IDS_CROFFICE_FORMAT_REVIEW_FAILED);
        break;
      }
      case IDS_CROFFICE_ACCEPT_PARAGRAPH_FORMAT:
      case IDS_CROFFICE_REJECT_PARAGRAPH_FORMAT:
      case IDS_CROFFICE_ACCEPT_INSERTIONS:
      case IDS_CROFFICE_REJECT_INSERTIONS:
      case IDS_CROFFICE_ACCEPT_DELETIONS:
      case IDS_CROFFICE_REJECT_DELETIONS: {
        if (!FinishComposition()) break;
        DocumentEdits action;
        if (id == IDS_CROFFICE_ACCEPT_PARAGRAPH_FORMAT || id == IDS_CROFFICE_REJECT_PARAGRAPH_FORMAT)
          action.accept_paragraph_formatting = id == IDS_CROFFICE_ACCEPT_PARAGRAPH_FORMAT;
        else if (id == IDS_CROFFICE_ACCEPT_INSERTIONS || id == IDS_CROFFICE_REJECT_INSERTIONS)
          action.accept_insertions = id == IDS_CROFFICE_ACCEPT_INSERTIONS;
        else
          action.accept_deletions = id == IDS_CROFFICE_ACCEPT_DELETIONS;
        ApplyPackageAction(std::move(action), IDS_CROFFICE_REVISION_FAILED);
        break;
      }
      case IDS_CROFFICE_RECALCULATE:
        if (FinishComposition()) {
          document_->RecalculateWorkbook();
          if (std::ranges::any_of(document_->worksheet_styles, [](const auto& sheet) { return !sheet.pivots.empty(); })) {
            DocumentEdits action;
            action.refresh_pivots = true;
            ApplyPackageAction(std::move(action), IDS_CROFFICE_PIVOT_REFRESH_FAILED);
          }
          RefreshFormulaDisplays();
          UpdateControls();
        }
        break;
      case IDS_CROFFICE_UNDO: QueueHistory(false); break;
      case IDS_CROFFICE_REDO: QueueHistory(true); break;
      case IDS_APP_CUT: Cut(); break;
      case IDS_APP_COPY: Copy(); break;
      case IDS_APP_PASTE: Paste(); break;
      case IDS_CROFFICE_NAVIGATION: ToggleNavigation(); break;
      case IDS_CROFFICE_SHOW_CROP_MARKS: SetOfficeCropMarks(!ShowOfficeCropMarks()); break;
      case IDS_CROFFICE_SLIDE_SHOW: StartPlayback(); break;
      case IDS_CROFFICE_FIT_WIDTH: FitWidth(); break;
      case IDS_CROFFICE_ACTUAL_SIZE: ActualSize(); break;
    }
  }

  void ToggleNavigation() { show_pane_ = !show_pane_; UpdateControls(); UpdatePosition(); }
  void FitWidth() { use_opening_zoom_ = false; fit_width_ = true; SyncWordViewport(); UpdateControls(); }
  void ActualSize() { SetZoom(100); }

  views::ImageButton* ZoomButton(int message, const gfx::VectorIcon& icon, int step) {
    auto* button = footer_->AddChildView(views::CreateVectorImageButtonWithNativeTheme(
        base::BindRepeating(&EditorView::StepZoom, base::Unretained(this), step), icon, 16));
    button->SetPreferredSize(gfx::Size(24, 24));
    button->SetRequestFocusOnPress(false);
    button->SetTooltipText(GetStringUTF16(message));
    button->GetViewAccessibility().SetName(GetStringUTF16(message));
    return button;
  }
  void OnSlideFitScale(double scale) {
    if (view_scale_ == scale) return;
    view_scale_ = scale;
    for (auto& [shape, frame] : slide_frames_)
      if (frame.picture) frame.picture->SetVectorScale(frame.picture_scale * scale);
    UpdateZoom();
  }

  void ToggleSlideFit() {
    if (!document_ || document_->format != "pptx" || !scaled_sheet_ || pages_.empty()) return;
    if (fit_slide_) {
      SetZoom(base::ClampRound(manual_scale_ * 100));
      return;
    }
    fit_slide_ = true;
    scaled_sheet_->FitToViewport(base::BindRepeating(&EditorView::OnSlideFitScale, weak_.GetWeakPtr()));
    scroll_->ScrollToOffset(gfx::PointF());
    UpdateControls();
  }

  void StepZoom(int step) { SetZoom(base::ClampRound(view_scale_ * 100) + step); }
  void SliderValueChanged(views::Slider*, float value, float, views::SliderChangeReason reason) override {
    if (reason != views::SliderChangeReason::kByUser) return;
    const bool word = document_ && document_->format == "docx";
    const bool slides = document_ && document_->format == "pptx";
    const int min = word || slides ? 10 : 25, max = word ? 500 : slides ? 400 : 300;
    SetZoom(base::ClampRound(value <= 0.5f ? min + 2 * value * (100 - min) :
                                             100 + (2 * value - 1) * (max - 100)));
  }
  void UpdateZoom() {
    int percent = base::ClampRound(view_scale_ * 100);
    zoom_->SetText(base::FormatPercent(percent));
    const bool word = document_ && document_->format == "docx";
    const bool slides = document_ && document_->format == "pptx";
    const int min = word || slides ? 10 : 25, max = word ? 500 : slides ? 400 : 300;
    slider_->SetValue(std::clamp(percent <= 100 ? .5f * (percent - min) / (100 - min) :
                                                  .5f + .5f * (percent - 100) / (max - 100), 0.f, 1.f));
    minus_->SetEnabled(percent > min);
    plus_->SetEnabled(percent < max);
  }
  void SetZoom(int percent) {
    if (!document_) return;
    use_opening_zoom_ = false;
    fit_width_ = false;
    fit_slide_ = false;
    const bool word = document_->format == "docx";
    const bool slides = document_->format == "pptx";
    manual_scale_ = std::clamp(percent, word || slides ? 10 : 25, word ? 500 : slides ? 400 : 300) / 100.0;
    if (document_->format == "docx") {
      SyncWordViewport();
    } else if (scaled_sheet_) {
      auto offset = scroll_->CurrentOffset();
      offset.Scale(manual_scale_ / view_scale_);
      view_scale_ = manual_scale_;
      for (auto& [shape, frame] : slide_frames_)
        if (frame.picture) frame.picture->SetVectorScale(frame.picture_scale * view_scale_);
      scaled_sheet_->SetScale(view_scale_);
      scroll_->DeprecatedLayoutImmediately();
      const auto viewport = scroll_->GetVisibleRect();
      offset.SetToMax(gfx::PointF());
      offset.SetToMin(gfx::PointF(std::max(0, scaled_sheet_->width() - viewport.width()),
                                  std::max(0, scaled_sheet_->height() - viewport.height())));
      scroll_->ScrollToOffset(offset);
      if (grid_) SyncWordViewport();
    }
    UpdateZoom();
    UpdateControls();
  }

  ParagraphField* WordFieldAt(size_t index, size_t page, size_t offset) {
    auto end = fragments_.upper_bound({index, page, offset});
    if (end != fragments_.begin()) {
      auto [block, p, start] = std::prev(end)->first;
      if (block == index && p == page) return std::prev(end)->second;
    }
    auto it = fields_.find({index, page});
    return it == fields_.end() ? nullptr : it->second.get();
  }

  void FieldFocused(size_t index, size_t page) {
    if (auto* manager = GetFocusManager()) {
      auto* field = views::AsViewClass<ParagraphField>(manager->GetFocusedView());
      if (field && field->index == index) fields_[{index, page}] = field;
    }
    if (updating_ || (active_ == index && active_page_ == page) || !fields_.contains({index, page})) return;
    if (grid_) {
      const auto& cell = document_->blocks[index];
      if (!document_->CanSelectCell(cell.section, {cell.row, cell.column})) return;
    }
    if (selected_shape_) { selected_shape_.reset(); RefreshSlideFills(); }
    active_ = index;
    active_page_ = page;
    if (grid_) {
      const auto& cell = document_->blocks[index];
      const CellAddress address{cell.row, cell.column};
      grid_->SelectCell(address, grid_->selected_address() != address);
    }
    if (auto it = slide_hosts_.find(index); it != slide_hosts_.end()) {
      it->second->SetFocusBehavior(views::View::FocusBehavior::NEVER);
      base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE,
          base::BindOnce(&EditorView::ReleaseInactiveSlideFields, weak_.GetWeakPtr()));
    }
    UpdatePosition();
    UpdateControls();
  }

  ParagraphField* ActiveField() const {
    if (!active_) return nullptr;
    auto it = fields_.find({*active_, active_page_});
    return it == fields_.end() ? nullptr : it->second.get();
  }
  views::Textfield* ClipboardTarget() const {
    if (sheet_tools_->input()->HasFocus()) return sheet_tools_->input();
    return ActiveField();
  }
  void ClipboardCommand(ui::TextEditCommand command) {
    auto* field = ClipboardTarget();
    if (!field || !field->IsTextEditCommandEnabled(command)) return;
    field->RequestFocus();
    if (field != sheet_tools_->input()) {
      static_cast<ParagraphField*>(field)->RunEditingCommand(command);
      return;
    }
    using Menu = ui::TouchEditable::MenuCommands;
    field->ExecuteCommand(std::to_underlying(command == ui::TextEditCommand::CUT ? Menu::kCut :
        command == ui::TextEditCommand::COPY ? Menu::kCopy : Menu::kPaste), 0);
  }
  void Cut() { ClipboardCommand(ui::TextEditCommand::CUT); }
  void Copy() { ClipboardCommand(ui::TextEditCommand::COPY); }
  void Paste() { ClipboardCommand(ui::TextEditCommand::PASTE); }

  void StyleSheetTab(size_t index, bool selected, bool animate = false) {
    const auto color = document_->worksheet_styles[document_->visible_sheets[index]].tab_color;
    sheet_buttons_[index]->SetAppearance(color, selected, animate);
  }

  void SyncSheetTabs() {
    const auto& visible = document_->visible_sheets;
    if (selected_sheet_tab_ && *selected_sheet_tab_ >= visible.size()) selected_sheet_tab_.reset();
    while (sheet_buttons_.size() > visible.size()) {
      auto* tab = sheet_buttons_.back().get();
      sheet_buttons_.pop_back();
      sheet_tabs_->RemoveChildViewT(tab);
    }
    for (size_t i = 0; i < visible.size(); ++i) {
      if (i == sheet_buttons_.size()) {
        auto* tab = sheet_tabs_->AddChildView(std::make_unique<WorksheetTabButton>(
            base::BindRepeating(&EditorView::SelectSheet, weak_.GetWeakPtr(), i)));
        sheet_buttons_.push_back(tab);
      }
      auto* tab = sheet_buttons_[i].get();
      StyleSheetTab(i, selected_sheet_tab_ == i);
      const auto& name = document_->sections[visible[i]];
      if (tab->GetText() != name) {
        tab->SetText(name);
        tab->SetTooltipText(name);
      }
    }
    // A bounds-scrolling viewport does not size its contents. Measure the
    // entire strip so FlexLayout can shrink the viewport while tabs scroll.
    const gfx::Size strip_size = sheet_tabs_->GetPreferredSize({});
    // Leave enough trailing space to keep the saved leading tab at the edge
    // even when the remaining tabs occupy less than one viewport.
    int leading_width = 0;
    for (size_t i = 0; i < std::min(visible.size(), document_->opening_tab_slot.value_or(0)); ++i)
      leading_width += sheet_buttons_[i]->GetPreferredSize().width();
    sheet_tabs_->SetSize(gfx::Size(base::ClampAdd(strip_size.width(), leading_width), strip_size.height()));
    sheet_tab_scroll_->SetPreferredSize(strip_size);
  }

  void AddWorksheet() {
    if (!document_ || busy_ || close_pending_ || confirm_cell_ || !document_->CanAddWorksheet() ||
        !FinishComposition()) return;
    DetachSheetFields();
    document_->AddWorksheet();
    SyncSheetTabs();
    const size_t sheet = document_->visible_sheets.back();
    RedrawSheet(sheet, document_->blocks.size());
    QueueSheetAddress(sheet, {1, 0}, true);
  }

  void UpdateSheetToolbar(ParagraphField* field, bool editable) {
    const auto address = grid_ ? grid_->selected_address() : std::nullopt;
    const size_t section = page_ < pages_.size() ? pages_[page_].section : SIZE_MAX;
    std::optional<SheetTrack> row, column;
    const CellStyle* style = nullptr;
    bool input_enabled = false;
    std::u16string value;
    if (address && section < document_->worksheet_styles.size()) {
      if (editable) {
        row = SheetTrack{section, SheetAxis::kRow, address->row};
        column = SheetTrack{section, SheetAxis::kColumn, address->column};
        if (!document_->CanResizeTrack(*row)) row.reset();
        if (!document_->CanResizeTrack(*column)) column.reset();
      }
      const auto index = field ? field->index : document_->CellPosition(section, *address);
      if (index < document_->blocks.size()) {
        const auto& cell = document_->blocks[index];
        if (cell.section == section && cell.row == address->row && cell.column == address->column) {
          input_enabled = editable && field && !field->GetReadOnly() && !field->length_draft;
          if (editable && field && document_->CanFormatSheetCell(section))
            style = &document_->cell_styles[cell.cell_style];
          const bool hide = document_->worksheet_styles[section].protected_contents &&
                            document_->cell_styles[cell.cell_style].hidden;
          if (draft_ && draft_->before.block == index) value = draft_->text;
          else if (cell.HasStoredFormula()) value = document_->FormulaTooltip(cell);
          else if (!hide || !document_->EnteredFormula(cell)) value = cell.Text();
        }
      }
    }
    sheet_tools_->Update(section, address, value, input_enabled, IsCommandIdEnabled(IDS_CROFFICE_RECALCULATE),
                         row, column, style, draft_.has_value(), document_->normal_font, document_->normal_font_points);
  }

  void FormatSheetCell(CellFormatCommand format, const CharacterFormat& font = {}) {
    if (!document_ || document_->format != "xlsx" || (busy_ && !saving_) || close_pending_ || !FinishComposition()) return;
    if (auto* field = ActiveField()) {
      document_->SetCellFormat({field->index, field->DocumentSelection()}, format, font);
      RefreshFields(field->index);
      RefreshFormulaDisplays();
      UpdateControls();
    }
  }

  void EditFormulaBar(std::u16string_view text) {
    auto* field = ActiveField();
    if (!document_ || document_->format != "xlsx" || !field || field->GetReadOnly() ||
        (busy_ && !saving_) || close_pending_ || confirm_cell_) return;
    if (!FitsExcelCell(text)) { Message(IDS_CROFFICE_CELL_TOO_LONG); return; }
    const auto& cell = document_->blocks[field->index];
    const auto original = cell.HasStoredFormula() ? document_->FormulaTooltip(cell) : cell.Text();
    if (text == original) draft_.reset();
    else draft_ = CellDraft{{field->index, gfx::Range(0, cell.Text().size())},
                            gfx::Range(text.size()), std::u16string(text)};
    UpdateControls();
  }

  void FinishFormulaBar(bool accept) {
    if (accept && !CommitCell()) return;
    if (!accept) CancelCell();
    if (auto* field = ActiveField()) field->RequestFocus();
  }

  void UpdateControls() {
    const bool ready = document_ && (!busy_ || document_->opening_viewport);
    const bool can_edit = document_ && (!busy_ || saving_) && !close_pending_;
    bool word = document_ && document_->format == "docx";
    bool book = document_ && document_->format == "xlsx";
    new_->SetEnabled(IsCommandIdEnabled(IDS_CROFFICE_NEW));
    open_->SetEnabled(IsCommandIdEnabled(IDS_CROFFICE_OPEN));
    auto* field = ActiveField();
    const bool slide = document_ && document_->format == "pptx";
    fit_slide_button_->SetVisible(slide);
    fit_slide_button_->SetEnabled(slide && !pages_.empty() && !close_pending_);
    fit_slide_button_->SetToggled(fit_slide_);
    const bool can_style = can_edit && field && !field->GetReadOnly();
    ai_button_->SetVisible(word || book);
    ai_button_->SetEnabled(!pages_.empty() && !busy_ && !picker_ && !script_running_ &&
                           !close_pending_ && !confirm_cell_ && (book || (word && can_edit && !document_->blocks.empty() &&
                           !document_->filling_forms)));

    // Font pickers take focus while the active slide text selection is retained.
    writer_scroll_->SetVisible(word || (slide && field));
    if (word || (slide && field)) {
      auto range = field ? field->DocumentSelection() : gfx::Range();
      writer_tools_->Update(field ? &document_->blocks[field->index] : nullptr, range,
                            field ? typing_.At(field->index, range) : nullptr, can_style, slide, ready && !script_running_);
    }
    sheet_tools_->SetVisible(book);
    if (book) UpdateSheetToolbar(field, can_edit && !confirm_cell_);
    shape_palette_->SetVisible(slide && selected_shape_ && document_->shape_fills.contains(*selected_shape_));
    shape_palette_->SetEnabled(can_edit);
    navigator_->SetVisible(slide);
    navigator_->SetEnabled(slide && !close_pending_);
    SetToolsVisible(tools_visible_);
    start_->SetVisible(!document_);
    workspace_->SetVisible(document_ != nullptr);
    pane_->SetVisible(word && show_pane_);
    if (slide_pane_->GetVisible() && !(slide && show_pane_)) slide_pane_->Reset();
    slide_pane_->SetVisible(slide && show_pane_);
    slide_divider_->SetVisible(slide && show_pane_);
    slide_pane_->SetEnabled(can_edit || (ready && !close_pending_));
    if (slide && show_pane_ && page_ < pages_.size()) {
      slide_pane_->Update(pages_.size(), pages_[page_].section,
                          gfx::Size(document_->paper_width, document_->paper_height), document_->revision(),
                          IsCommandIdEnabled(IDS_CROFFICE_SLIDE_SHOW));
    }
    pane_->SetEnabled(can_edit || (ready && !close_pending_));
    sheets_->SetVisible(book && !document_->visible_sheets.empty());
    sheets_->SetEnabled(can_edit || (ready && !close_pending_));
    add_sheet_->SetEnabled(book && !busy_ && !close_pending_ && !confirm_cell_ && document_->CanAddWorksheet());
    footer_->SetVisible(document_ != nullptr);
    if (document_ && pages_.empty()) UpdateZoom();
    if (document_) state_->SetText(GetStringUTF16(document_->opening_viewport ? IDS_CROFFICE_OPENING : saving_ ? IDS_CROFFICE_SAVING :
        (document_->dirty() || !length_drafts_.empty() || draft_ || path_.empty() ? IDS_CROFFICE_MODIFIED : IDS_CROFFICE_SAVED)));
    keep_value_->SetVisible(confirm_cell_);
    revert_value_->SetVisible(confirm_cell_);
    scroll_->SetEnabled((ready || saving_) && !close_pending_ && !confirm_cell_);
    previous_->SetVisible(!word && pages_.size() > 1);
    next_->SetVisible(previous_->GetVisible());
    const size_t navigation_page = RequestedPage();
    previous_->SetEnabled(ready && navigation_page > 0 && !close_pending_);
    next_->SetEnabled(ready && navigation_page + 1 < pages_.size() && !close_pending_);
    discard_->SetVisible(close_pending_ && document_ && !busy_ && !picker_);
    cancel_->SetVisible(discard_->GetVisible());
    std::u16string prompt;
    if (book && field && status_->GetText().empty() && !discard_->GetVisible()) {
      const auto& block = document_->blocks[field->index];
      if (auto* rule = document_->worksheet_styles[block.section].Validation({block.row, block.column}))
        prompt = rule->prompt;
    }
    cell_prompt_->SetText(prompt);
    cell_prompt_->SetVisible(!prompt.empty());
    status_->SetVisible(prompt.empty());
    notice_->SetVisible(!status_->GetText().empty() || discard_->GetVisible() || !prompt.empty());
    save_notice_->SetVisible(discard_->GetVisible());
    save_notice_->SetEnabled(IsCommandIdEnabled(IDS_CROFFICE_SAVE));
    host_->EditorChanged(this);
  }

  void Message(int id) {
    if (confirm_cell_) { UpdateControls(); return; }
    status_->SetText(id ? GetStringUTF16(id) : std::u16string());
    UpdateControls();
  }

  void Loaded(std::unique_ptr<OfficeDocument> result) { InstallDocument(std::move(result), false); }

  void InstallDocument(std::unique_ptr<OfficeDocument> result, bool contents_change, std::optional<Cursor> restore = {}) {
    StopPlayback();
    pending_style_cursor_ = restore;
    base::AutoReset<bool> installing(&installing_viewport_, true);
    const bool replacing = document_ && document_->opening_viewport;
    const bool partial = result && result->opening_viewport;
    busy_ = partial;
    if (!result) {
      if (replacing) {
        DetachSheetFields();
        updating_ = false;
        pictures_.reset();
        pages_.clear();
        document_.reset();
      }
      wanted_viewport_.reset();
      path_.clear();
      Message(IDS_CROFFICE_OPEN_ERROR);
      if (close_pending_) host_->ResumeClose();
      if (opening_layout_) SchedulePagination();
      return;
    }
    std::optional<size_t> target = partial ? result->opening_viewport->section : result->opening_sheet;
    if (replacing && !partial)
      target = wanted_viewport_ ? wanted_viewport_->section : document_->opening_viewport->section;
    const bool same_page = replacing && target == document_->opening_viewport->section;
    std::optional<gfx::Point> origin;
    if (same_page && scaled_sheet_) {
      if (scaled_sheet_->IsDrawn() && !SheetViewport().IsEmpty()) origin = SheetViewport().origin();
      else if (!GetVisible() && (!grid_ || !grid_->TakeOpeningOffset()))
        origin = gfx::Point(base::ClampRound(saved_offset_.x() / view_scale_),
                            base::ClampRound(saved_offset_.y() / view_scale_));
    }
    const auto selection = same_page && grid_ ? grid_->selected_address() : std::nullopt;
    wanted_viewport_.reset();
    pagination_timer_.Stop();
    opening_layout_.reset();
    draft_.reset();
    length_drafts_.clear();
    confirm_cell_ = false;
    reflow_timer_.Stop();
    reflow_pending_ = false;
    live_pages_.clear();
    slide_markers_.clear();
    selected_shape_.reset();
    slide_frames_.clear();
    slide_hosts_.clear();
    fragments_.clear();
    fields_.clear();
    active_.reset();
    reveal_opening_cell_ = false;
    grid_ = nullptr;
    scaled_sheet_ = nullptr;
    scroll_->SetContents(nullptr);
    typing_.cursor.reset();
    slide_pane_->Reset();
    ++comment_epoch_;
    selected_comment_.reset();
    document_ = std::move(result);
    writer_tools_->SetStyles(document_->paragraph_style_names);
    if (!replacing) pictures_ = std::make_unique<PictureLoader>(document_->snapshot);
    icon_ = DocumentIcon(document_->format);
    pages_.clear();
    references_.clear();
    locations_.clear();
    page_ = 0;
    if (!replacing && !contents_change) {
      selected_sheet_tab_.reset();
      saved_workbook_tabs_.reset();
      pending_first_tab_ = document_->opening_tab_slot;
      shown_slide_.reset();
      previous_slide_.reset();
      show_pane_ = document_->format == "pptx";
      if (show_pane_) slide_pane_->RestorePaneWidth();
      fit_slide_ = false;
      use_opening_zoom_ = true;
      const auto& mode = document_->word_zoom_mode;
      align_opening_text_ = mode == "textFit";
      fit_width_ = mode == "bestFit" || mode == "fullPage" || mode == "textFit" || !document_->word_zoom_percent;
      manual_scale_ = document_->word_zoom_percent.value_or(100) / 100.;
      view_scale_ = fit_width_ ? 1.0 : manual_scale_;
      if (document_->format == "pptx") {
        const auto& view = document_->slide_view;
        fit_slide_ = view.fit;
        view_scale_ = manual_scale_ = view.scale;
        if (!view.fit && view.origin)
          origin = gfx::Point(std::max(0, view.origin->x() + 24), std::max(0, view.origin->y() + 16));
      }
    }
    // The continuous canvas only positions pages. Give each live page its own
    // drawing layer so that the full document never needs raster tiles.
    scroll_->SetContentsLayerType(ui::LAYER_NOT_DRAWN);
    metrics_.clear();
    IndexFields();
    if (document_->format == "docx") {
      locations_.resize(document_->blocks.size());
      opening_layout_ = std::make_unique<WordPagination>(document_->blocks.size(), StoryMeasurer());
      UpdateControls();
      AdvanceOpening();
      if (close_pending_) host_->ResumeClose();
      return;
    }
    if (document_->format == "xlsx") SyncSheetTabs();
    RebuildPages();
    std::optional<size_t> selected;
    if (target && document_->format == "pptx" && *target < pages_.size()) page_ = *target;
    if (target && document_->format == "xlsx") {
      const size_t sheet = *target;
      auto page = std::ranges::lower_bound(pages_, sheet, {}, &BlockPage::section);
      if (page != pages_.end() && page->section == sheet) {
        page_ = page - pages_.begin();
        const auto& styles = document_->worksheet_styles[sheet];
        const auto cell = styles.Anchor(selection.value_or(styles.active_cell));
        const auto key = std::tuple(sheet, cell.row, cell.column);
        auto address = [](const Block& b) { return std::tuple(b.section, b.row, b.column); };
        auto& blocks = document_->blocks;
        auto it = std::ranges::lower_bound(blocks, key, {}, address);
        if (it != blocks.end() && address(*it) == key && !styles.Hidden(cell) && document_->CanSelectCell(sheet, cell)) {
          selected = it - blocks.begin();
          page_ = PageForBlock(*selected);
        } else if (!partial && !selection && styles.selected_ranges.empty()) {
          for (size_t i = page->first; i < page->end; ++i) {
            const auto& block = blocks[i];
            if (block.merge_covered || styles.Hidden({block.row, block.column}) ||
                !document_->CanSelectCell(sheet, {block.row, block.column})) continue;
            selected = i;
            break;
          }
        }
      }
    }
    DrawPage();
    if (selected && grid_ && grid_->ContainsCell(*selected)) {
      const bool saved_origin = document_->worksheet_styles[pages_[page_].section].pane_origin.has_value();
      if (saved_origin || origin || partial) grid_->Materialize(*selected);
      else EnsureSheetField(*selected, page_);
      if (auto it = fields_.find({*selected, page_}); it != fields_.end()) {
        FieldFocused(*selected, page_);
        reveal_opening_cell_ = !saved_origin && !origin && !partial;
        RevealOpeningCell();
      }
    }
    if (origin && !fit_slide_) {
      scroll_->DeprecatedLayoutImmediately();
      if (grid_) grid_->TakeOpeningOffset();
      ScrollSheet(*origin);
      if (document_->format == "pptx" && !GetVisible())
        saved_offset_ = gfx::PointF(origin->x() * view_scale_, origin->y() * view_scale_);
      if (grid_ && selection) grid_->SelectCell(*selection);
    }
    Message(!partial && ((document_->blocks.empty() && document_->format != "pptx" &&
        !std::ranges::any_of(document_->worksheet_styles, &WorksheetStyles::chart_sheet)) || pages_.empty()) ? IDS_CROFFICE_EMPTY : 0);
    if (close_pending_ && !partial) host_->ResumeClose();
  }

  void RevealOpeningCell() {
    if (!reveal_opening_cell_ || !IsDrawn()) return;
    reveal_opening_cell_ = false;
    if (auto* field = ActiveField()) {
      scroll_->DeprecatedLayoutImmediately();
      field->RevealSelection(gfx::Range(0));
    }
  }

  void IndexFields() {
    text_references_.clear();
    auto collect_refs = [&](const Block& block) {
      for (const auto& run : block.runs)
        if (run.text_reference) text_references_.insert(run.field_target);
    };
    for (const auto& [part, story] : document_->word_stories)
      for (const auto& block : story) collect_refs(block);
    field_blocks_.clear();
    for (size_t i = 0; i < document_->blocks.size(); ++i) {
      collect_refs(document_->blocks[i]);
      if (std::ranges::any_of(document_->blocks[i].runs, [](const Run& run) { return !run.field_code.empty(); }))
        field_blocks_.push_back(i);
    }
  }

  void SchedulePagination() {
    pagination_timer_.Start(FROM_HERE, base::Milliseconds(1), this, &EditorView::AdvanceOpening);
  }

  void RestoreStyleCursor() {
    if (!pending_style_cursor_ || pages_.empty() || !GetVisible()) return;
    const Cursor cursor = *pending_style_cursor_;
    if (cursor.block >= locations_.size() || locations_[cursor.block].empty()) return;
    // A long paragraph may span several pages. Wait for its entire selection.
    if (opening_layout_ && pages_.back().end <= cursor.block + 1) return;
    pending_style_cursor_.reset();
    active_ = cursor.block;
    active_page_ = PageForBlock(cursor.block, cursor.selection.end());
    EnsureWordPage(active_page_);
    if (auto* field = WordFieldAt(cursor.block, active_page_, cursor.selection.end()))
      field->RevealSelection(cursor.selection);
    UpdateControls();
  }

  void AdvanceOpening() {
    if (!GetVisible() || !opening_layout_ || reflow_pending_) return;
    const bool first = pages_.empty();
    const bool done = opening_layout_->Advance(*document_, metrics_,
        base::TimeTicks::Now() + base::Milliseconds(6), first ? 1u : SIZE_MAX);
    if (done) {
      if (std::ranges::any_of(fields_, [](const auto& item) { return item.second->IsIMEComposing(); })) {
        pagination_timer_.Start(FROM_HERE, base::Milliseconds(100), this, &EditorView::AdvanceOpening);
        return;
      }
      auto measured = std::move(opening_layout_->pages);
      if (first) {
        opening_layout_.reset();
        RebuildPages(std::move(measured));
        DrawPage();
        Message(document_->blocks.empty() ? IDS_CROFFICE_EMPTY : 0);
      } else {
        ReflowWithPages(std::move(measured));
      }
      RestoreStyleCursor();
      return;
    }
    const size_t published = pages_.size();
    while (pages_.size() < opening_layout_->complete_pages()) {
      const size_t p = pages_.size();
      pages_.push_back(opening_layout_->pages[p]);
      for (const auto& piece : pages_.back().pieces)
        if (!piece.repeated) locations_[piece.block].emplace_back(piece.first_character, p);
    }
    if (pages_.size() != published) {
      if (first) {
        DrawPage();
        Message(0);
      } else {
        SetWordCanvasSize();
        ScheduleWordViewport();
        UpdatePosition();
        if (published == 1) UpdateControls();
      }
    }
    RestoreStyleCursor();
    SchedulePagination();
  }

  bool RenumberFootnotes() {
    if (!std::ranges::any_of(document_->word_sections, [](const auto& s) { return s.note_restart == "eachPage"; }))
      return false;
    std::map<int, size_t> anchors;
    for (size_t i = 0; i < pages_.size(); ++i)
      for (int id : pages_[i].note_references) anchors.try_emplace(id, i);
    std::map<int, std::u16string> labels;
    size_t previous_page = SIZE_MAX, previous_section = SIZE_MAX;
    int64_t number = 1;
    bool changed = false;
    for (size_t i = 0; i < document_->blocks.size(); ++i) {
      auto& block = document_->blocks[i];
      const auto& section = document_->word_sections[block.section];
      if (block.section != previous_section) {
        if (previous_section == SIZE_MAX || section.note_restart == "eachSect") number = section.note_start;
        previous_section = block.section;
      }
      size_t offset = 0;
      for (auto& run : block.runs) {
        size_t length = run.text.size();
        if (run.footnote_mark && run.footnote_id >= 0 && length) {
          auto [it, added] = labels.try_emplace(run.footnote_id);
          if (added) {
            auto anchor = anchors.find(run.footnote_id);
            size_t page = anchor == anchors.end() ? PageForBlock(i, offset) : anchor->second;
            if (section.note_restart == "eachPage" && page != previous_page)
              number = section.note_start;
            it->second = WordNumber(number++, section.note_format);
            previous_page = page;
          }
          if (run.text != it->second) {
            block.original[run.origin].text = run.text = it->second;
            metrics_[i].width = 0;
            changed = true;
          }
        }
        offset += length;
      }
    }
    for (const auto& [id, label] : labels) {
      auto found = document_->footnote_ranges.find(id);
      if (found == document_->footnote_ranges.end()) continue;
      for (size_t i = found->second.first; i < found->second.second; ++i)
        for (auto& run : document_->footnote_paragraphs[i].runs)
          if (run.footnote_mark && run.text != label) { run.text = label; changed = true; }
    }
    return changed;
  }

  bool RebuildPages(std::vector<BlockPage> measured = {}) {
    bool field_values_changed = false;
    if (document_->format == "docx") {
      document_->RefreshCaptionFields();
      // Resolving a bookmark can change the number of digits in a TOC entry,
      // and hence the wrapping of a long title. Reuse all other line metrics.
      for (int pass = 0; pass < 4; ++pass) {
        pages_ = measured.empty() ? PaginateWord(*document_, metrics_, StoryMeasurer()) : std::move(measured);
        measured.clear();
        page_ = std::min(page_, pages_.size() - 1);
        locations_.assign(document_->blocks.size(), {});
        section_page_counts_.assign(document_->word_sections.size(), 0);
        for (size_t p = 0; p < pages_.size(); ++p) {
          std::set<size_t> sections{pages_[p].section};
          for (const auto& piece : pages_[p].pieces)
            if (!piece.repeated) sections.insert(document_->blocks[piece.block].section);
          for (size_t section : sections) ++section_page_counts_[section];
          for (const auto& piece : pages_[p].pieces)
            if (!piece.repeated) locations_[piece.block].emplace_back(piece.first_character, p);
        }
        for (auto& page : pages_) page.number.section_pages = section_page_counts_[page.section];
        references_.clear();
        for (const auto& [name, mark] : document_->bookmarks) {
          size_t index = document_->BookmarkBlock(mark);
          if (index >= locations_.size()) continue;
          auto& ref = references_[name];
          ref.page = pages_[PageForBlock(index, BookmarkOffset({index, mark.first_run}))].number;
          if (text_references_.contains(name)) ref.text = document_->BookmarkText(name);
        }
        bool changed = RenumberFootnotes();
        if (changed) note_labels_changed_ = true;
        if (pass == 3) break;
        for (size_t p = 0; p < pages_.size() && !changed; ++p) {
          const auto& layout = pages_[p];
          changed = layout.header_height != MeasurePageStory(layout, p, true) ||
                    layout.footer_height != MeasurePageStory(layout, p, false);
        }
        for (size_t i : field_blocks_) {
          std::map<size_t, std::u16string> values;
          size_t offset = 0;
          for (const auto& run : document_->blocks[i].runs) {
            if (!run.field_code.empty() && (document_->reliable_page_fields || (document_->updated_contents && run.toc_page) || run.sequence_result || run.text_reference || run.section_field == Run::SectionField::kNumber)) {
              auto value = PageFieldText(run, FieldNumber(i, offset), FieldPageCount(), references_);
              if (value != run.text) values.emplace(run.origin, std::move(value));
            }
            offset += run.text.size();
          }
          if (metrics_[i].field_values != values) {
            field_values_changed = true;
            metrics_[i].field_values = std::move(values);
            metrics_[i].width = 0;
            changed = true;
          }
        }
        if (!changed) break;
      }
      return field_values_changed;
    }
    pages_.clear();
    size_t begin = 0;
    // A worksheet occupies one continuous scroll surface.
    for (size_t section = 0; section < document_->sections.size(); ++section) {
      const bool book = document_->format == "xlsx";
      const bool visible = !book || std::ranges::binary_search(document_->visible_sheets, section);
      size_t first = begin;
      while (begin < document_->blocks.size() && document_->blocks[begin].section == section) ++begin;
      if (visible) pages_.push_back({section, first, begin});
    }
    return false;
  }

  void Reflow() { ReflowWithPages({}); }

  void ReflowWithPages(std::vector<BlockPage> measured, bool refresh_layout = false) {
    if (!document_ || document_->format != "docx" || pages_.empty())
      return;
    const gfx::Rect visible = scroll_->GetVisibleRect();
    auto* canvas = scroll_->contents();
    gfx::PointF offset = scroll_->CurrentOffset();
    std::optional<size_t> focused;
    gfx::SelectionModel selection;
    size_t line_start = 0;
    size_t caret_character = 0;
    size_t old_focus_page = 0;
    std::optional<int> caret_y;
    bool fragment_visible = false;
    for (const auto& [i, field] : fields_) {
      if (field->IsIMEComposing()) return;
      if (field->HasFocus()) {
        focused = i.first;
        old_focus_page = i.second;
        selection = field->DocumentSelectionModel();
        line_start = field->CaretLineStart();
        caret_character = selection.caret_pos();
        if (field->fragment()) {
          // At a shared boundary, keep the caret attached to its visual fragment.
          if (caret_character > field->fragment_start() &&
              (caret_character == field->fragment_start() + field->GetText().size() ||
               selection.caret_affinity() == gfx::CURSOR_BACKWARD)) --caret_character;
          line_start = caret_character;
        }
        const auto caret = field->CaretInCanvas(canvas);
        const auto& page = pages_[i.second];
        for (const auto& piece : page.pieces) {
          if (piece.block != i.first || (field->fragment() && piece.text_start != field->fragment_start())) continue;
          auto fragment = views::View::ConvertRectToTarget(live_pages_.at(i.second), canvas, piece.bounds);
          fragment.Intersect(visible);
          fragment_visible = !fragment.IsEmpty();
          if (fragment.Intersects(caret)) caret_y = caret.y();
          break;
        }
      }
    }
    reflow_pending_ = false;
    const bool was_opening = opening_layout_ != nullptr;
    pagination_timer_.Stop();
    opening_layout_.reset();
    auto old_pages = std::move(pages_);
    auto old_refs = references_;
    if (refresh_layout) metrics_.clear();
    note_labels_changed_ = false;
    bool fields_changed = RebuildPages(std::move(measured));
    // A new running header or caption can have the same dimensions as the old one.
    fields_changed |= !document_->referenced_paragraphs.empty() || was_opening ||
                      old_refs != references_ || pages_.size() != old_pages.size();
    refresh_layout |= note_labels_changed_;
    if (!refresh_layout && !fields_changed && pages_ == old_pages) {
      if (fragment_visible) FollowCaret();
      return;
    }

    // Keep controls whose paragraph range is unchanged, including a live caret.
    for (auto it = live_pages_.begin(); it != live_pages_.end();) {
      size_t n = it->first;
      if (!refresh_layout && n < pages_.size() && old_pages[n].section == pages_[n].section && old_pages[n].number == pages_[n].number &&
          old_pages[n].first_in_section == pages_[n].first_in_section && old_pages[n].pieces == pages_[n].pieces &&
          old_pages[n].body_top == pages_[n].body_top && old_pages[n].body_bottom == pages_[n].body_bottom &&
          old_pages[n].header_height == pages_[n].header_height && old_pages[n].footer_height == pages_[n].footer_height &&
          old_pages[n].cell_borders == pages_[n].cell_borders &&
          old_pages[n].cell_fills == pages_[n].cell_fills && old_pages[n].pictures == pages_[n].pictures &&
          old_pages[n].footnotes == pages_[n].footnotes && old_pages[n].line_numbers == pages_[n].line_numbers &&
          (!pages_[n].beneath_note_height || old_pages[n].body_extent == pages_[n].body_extent) &&
          (!fields_changed || !it->second->has_page_fields())) {
        ++it;
      } else {
        it = RemoveWordPage(it, old_pages[n]);
      }
    }
    SetWordCanvasSize();
    scroll_->DeprecatedLayoutImmediately();
    std::optional<gfx::Rect> reveal;
    if (focused) {
      active_ = *focused;
      active_page_ = PageForBlock(*focused, line_start);
      EnsureWordPage(active_page_);
      auto* field = WordFieldAt(*focused, active_page_, caret_character);
      if (!field->HasFocus()) {
        field->RestoreDocumentSelection(selection);
        field->RequestFocus();
      }
      const auto caret = field->CaretInCanvas(canvas);
      if (caret_y) offset.Offset(0, caret.y() - *caret_y);
      else if (fragment_visible && old_focus_page != active_page_) reveal = caret;
    }
    // Restoring focus may have scrolled the full paragraph. Restore the
    // viewport last, keeping a visible caret at its former screen height.
    const auto viewport = scroll_->GetVisibleRect();
    offset.set_y(std::clamp(offset.y(), 0.0f, float(std::max(0, canvas->height() - viewport.height()))));
    scroll_->ScrollToOffset(offset);
    if (reveal) canvas->ScrollRectToVisible(*reveal);
    SyncWordViewport();
    UpdatePosition();
    UpdateControls();
  }

  void UpdatePosition() {
    if (!document_ || pages_.empty()) { position_->SetText({}); return; }
    bool word = document_->format == "docx";
    bool slides = document_->format == "pptx";
    size_t section = pages_[page_].section;
    const auto& tabs = document_->visible_sheets;
    size_t tab = std::ranges::lower_bound(tabs, section) - tabs.begin();
    std::u16string position;
    if (slides || word) {
      position = l10n_util::GetStringFUTF16(slides ? IDS_CROFFICE_SLIDE_NUMBER : IDS_CROFFICE_PAGE_NUMBER,
                                            base::FormatNumber((slides ? section : page_) + 1));
      if (!opening_layout_) position += u" / " + base::FormatNumber(slides ? document_->sections.size() : pages_.size());
    } else {
      position = document_->sections[section] + u"  " + base::FormatNumber(tab + 1) + u" / " +
                 base::FormatNumber(tabs.size());
      if (active_) position += u"   " + document_->blocks[*active_].caption;
      else if (grid_ && grid_->selected_address()) position += u"   " + base::ASCIIToUTF16(grid_->selected_address()->Name());
    }
    position_->SetText(position);
    UpdateZoom();
    if (show_pane_ && word) pane_->Update(pages_.size(), page_);
    if (word || slides) return;
    if (tab >= sheet_buttons_.size() || selected_sheet_tab_ == tab) return;
    const bool switching = selected_sheet_tab_.has_value();
    if (switching) StyleSheetTab(*selected_sheet_tab_, false);
    selected_sheet_tab_ = tab;
    StyleSheetTab(tab, true, switching);
    reveal_sheet_tab_ = true;
    sheets_->DeprecatedLayoutImmediately();
    RevealSelectedSheetTab();
  }

  void RevealSelectedSheetTab() {
    if (!reveal_sheet_tab_ || !selected_sheet_tab_ || !sheet_tab_scroll_->IsDrawn() ||
        sheet_tab_scroll_->GetVisibleRect().IsEmpty()) return;
    const size_t slot = pending_first_tab_.value_or(*selected_sheet_tab_);
    if (slot >= sheet_buttons_.size()) return;
    auto* tab = sheet_buttons_[slot].get();
    if (tab->GetLocalBounds().IsEmpty()) return;
    reveal_sheet_tab_ = false;
    if (pending_first_tab_) {
      pending_first_tab_.reset();
      sheet_tab_scroll_->ScrollToOffset(gfx::PointF(tab->x(), 0));
    } else tab->ScrollRectToVisible(tab->GetLocalBounds());
  }

  void SelectSheet(size_t slot) {
    pending_first_tab_.reset();
    if (document_ && slot < document_->visible_sheets.size()) Jump(document_->visible_sheets[slot]);
  }
  void Jump(size_t index) {
    if (!document_ || pages_.empty() || close_pending_) return;
    if (document_->opening_viewport) {
      if (installing_viewport_) return;
      if (document_->opening_viewport->section == index) wanted_viewport_.reset();
      else RequestViewport(index, 0);
      UpdateControls();
      return;
    }
    if ((busy_ && !saving_) || !FinishComposition()) return;
    if (document_->format == "docx") {
      if (index < pages_.size()) {
        const int y = DisplayLength(pages_[index].top);
        scroll_->ScrollToOffset(gfx::PointF(scroll_->CurrentOffset().x(), y));
        SyncWordViewport();
      }
      return;
    }
    auto it = std::ranges::lower_bound(pages_, index, {}, &BlockPage::section);
    if (it == pages_.end()) return;
    page_ = it - pages_.begin();
    DrawPage();
  }

  ParagraphField* AddField(views::View* host, size_t i, size_t page, bool word) {
    const auto& block = document_->blocks[i];
    const CellValidation* rule = document_->format == "xlsx" ?
        document_->worksheet_styles[block.section].Validation({block.row, block.column}) : nullptr;
    views::BoxLayout* list_layout = nullptr;
    const bool selectable = document_->format != "xlsx" || document_->CanSelectCell(block.section, {block.row, block.column});
    if (selectable && rule && rule->show_list && block.editable) {
      host = host->AddChildView(std::make_unique<views::View>());
      list_layout = host->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kHorizontal));
    }
    auto* field = host->AddChildView(std::make_unique<ParagraphField>(
        i, *document_, this, base::BindRepeating(&EditorView::QueueHistory, weak_.GetWeakPtr()),
        base::BindRepeating(&EditorView::FollowTextLink, weak_.GetWeakPtr()),
        word ? WordInsets(*document_, i) : document_->format == "pptx" && document_->blocks[i].shape >= 0 ? gfx::Insets() : document_->format == "xlsx" ? gfx::Insets::VH(0, 2) : gfx::Insets::VH(4, 6), word, typing_,
        base::BindRepeating(&EditorView::FieldFocused, weak_.GetWeakPtr(), i, page)));
    if (!selectable) {
      field->SetFocusBehavior(views::View::FocusBehavior::NEVER);
      field->SetCanProcessEventsWithinSubtree(false);
      field->SetReadOnly(true);
    }
    fields_[{i, page}] = field;
    if (list_layout) {
      list_layout->SetFlexForView(field, 1);
      host->AddChildView(std::make_unique<CellListButton>(*document_, i, *rule,
          base::BindRepeating(&EditorView::ChooseCellValue, weak_.GetWeakPtr(), i, page)));
    }
    if (auto it = length_drafts_.find(i); it != length_drafts_.end()) {
      field->length_draft = true;
      field->SetText(it->second.text);
    }
    return field;
  }

  bool ReleaseSheetCell(size_t index) {
    auto it = fields_.find({index, page_});
    if (it == fields_.end()) return true;
    if (active_ == index || length_drafts_.contains(index) || it->second->HasFocus() || it->second->IsIMEComposing() ||
        (draft_ && draft_->before.block == index)) return false;
    fields_.erase(it);
    return true;
  }

  gfx::Rect SheetViewport() const {
    return gfx::ScaleToEnclosingRect(scroll_->GetVisibleRect(), 1. / view_scale_);
  }

  void ScrollSheet(gfx::Point point) {
    if (grid_) grid_->AllowScrollOrigin(point, SheetViewport().size());
    scroll_->ScrollToOffset(gfx::PointF(point.x() * view_scale_, point.y() * view_scale_));
  }

  ParagraphField* EnsureSheetField(size_t i, size_t page, size_t offset = 0) {
    if (auto it = fragments_.upper_bound({i, page, offset}); it != fragments_.begin()) {
      const auto& [key, field] = *std::prev(it);
      if (std::get<0>(key) == i && std::get<1>(key) == page) return field;
    }
    if (grid_ && grid_->ContainsCell(i)) {
      const auto viewport = SheetViewport();
      const auto target = grid_->OffsetFor(i, viewport);
      if (target != viewport.origin()) ScrollSheet(target);
      grid_->UpdateViewport(SheetViewport());
      grid_->Materialize(i);
    }
    if (auto it = fields_.find({i, page}); it != fields_.end()) return it->second;
    auto* host = slide_hosts_.at(i).get();
    auto* field = AddField(host, i, page, false);
    host->DeprecatedLayoutImmediately();
    return field;
  }

  void QueueTrackResize(SheetTrack track, double size) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, base::BindOnce(
        [](base::WeakPtr<EditorView> editor, std::unique_ptr<views::ViewTracker> source, SheetTrack track, double size) {
          if (!editor || !editor->grid_ || editor->grid_ != source->view() || editor->close_pending_ ||
              (editor->busy_ && !editor->saving_) || !editor->FinishComposition()) return;
          editor->ApplySheetStructure([&] { editor->document_->ResizeTrack(track, size); });
        }, weak_.GetWeakPtr(), std::make_unique<views::ViewTracker>(grid_), track, size));
  }

  void QueueSheetAddress(size_t sheet, CellAddress address, bool reveal) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE,
        base::BindOnce(&EditorView::OpenSheetAddress, weak_.GetWeakPtr(),
                       std::make_unique<views::ViewTracker>(grid_), sheet, address, reveal));
  }

  void OpenSheetAddress(std::unique_ptr<views::ViewTracker> source, size_t sheet, CellAddress address, bool reveal) {
    if (!grid_ || grid_ != source->view() || close_pending_ || pages_[page_].section != sheet) return;
    address = document_->worksheet_styles[sheet].Anchor(address);
    if (!document_->CanSelectCell(sheet, address)) return;
    if (document_->opening_viewport) {
      active_.reset();
      grid_->SelectCell(address, true);
      if (document_->worksheet_styles[sheet].notes.contains(address)) grid_->RequestFocus();
      UpdatePosition();
      UpdateControls();
      return;
    }
    if ((busy_ && !saving_) || !FinishComposition()) return;
    grid_->SelectCell(address, true);
    std::optional<size_t> index;
    const size_t i = document_->CellPosition(sheet, address);
    if (i < document_->blocks.size()) {
      const auto& cell = document_->blocks[i];
      if (cell.section == sheet && cell.row == address.row && cell.column == address.column) index = i;
    }
    if (!index && (document_->worksheet_styles[sheet].protected_contents || document_->worksheet_styles[sheet].scalars->contains(address) ||
                   document_->CanWriteFormula(sheet, {Aggregate::kUnevaluated, {}, address, {}}))) {
      typing_.cursor.reset();
      base::AutoReset<bool> updating(&updating_, true);
      active_.reset();
      fields_.clear();
      grid_->RemoveCellEditors();
      index = document_->OpenBlankCell(sheet, address, true);
      RebuildPages();
      grid_->IndexCells(pages_[page_]);
      grid_->RefreshPaintedCells();
    }
    if (index && grid_->ContainsCell(*index)) {
      if (reveal) EnsureSheetField(*index, page_)->RequestFocus();
      else {
        grid_->Materialize(*index);
        fields_.at({*index, page_})->RequestFocus();
      }
    } else {
      if (document_->worksheet_styles[sheet].notes.contains(address)) grid_->RequestFocus();
      else if (auto* field = ActiveField(); field && field->HasFocus()) GetFocusManager()->SetFocusedView(nullptr);
      active_.reset();
      UpdatePosition();
      UpdateControls();
    }
  }

  void DisplayShapeOffset(int shape, gfx::Vector2d offset) {
    auto& frame = slide_frames_.at(shape);
    const auto delta = offset - frame.display_offset;
    if (delta.IsZero()) return;
    for (views::View* view : {static_cast<views::View*>(frame.artwork.get()), frame.text.get(),
                              static_cast<views::View*>(frame.picture.get()), frame.action.get()}) {
      if (!view) continue;
      auto transform = view->GetTransform();
      transform.PostTranslate(delta.x(), delta.y());
      view->SetTransform(transform);
    }
    frame.display_offset = offset;
  }

  void PreviewSlideMove(int shape, gfx::Vector2d delta) {
    for (const auto& [id, frame] : slide_frames_) {
      if (document_->MovesWith(id, shape))
        DisplayShapeOffset(id, document_->SlideOffset(id, document_->shape_offsets) + delta);
      auto connector = document_->slide_connections.find(id);
      if (frame.artwork && connector != document_->slide_connections.end())
        frame.artwork->PositionConnector(*document_, connector->second, shape, delta);
    }
  }

  void DragSlideShape(int shape, gfx::Vector2d delta, bool commit) {
    if (!document_ || !slide_frames_.contains(shape) || !document_->shape_offsets.contains(shape)) return;
    const auto initial = document_->shape_offsets.at(shape);
    if (delta.IsZero() || busy_ || close_pending_) {
      PreviewSlideMove(shape, {});
      return;
    }
    const auto& slide = pages_[page_];
    const auto& settings = document_->slide_view;
    auto bounds_for = [&](int id, gfx::Size size) {
      return document_->slide_transforms.at(id).MapRect(gfx::RectF(gfx::SizeF(size)));
    };
    auto* art = slide_frames_.at(shape).artwork.get();
    auto local = art->GetLocalBounds();
    local.Inset(art->Padding());
    auto bounds = bounds_for(shape, local.size());
    bounds.Offset(delta.x(), delta.y());
    // Choose the closest edge or centre independently on each axis.
    float best_x = 6 / view_scale_, best_y = best_x;
    float dx = 0, dy = 0;
    auto adjust = [](float distance, float& best, float& correction) {
      if (std::abs(distance) < best) { best = std::abs(distance); correction = distance; }
    };
    if (settings.snap_grid) {
      auto grid = [](float v, float step) { return std::round(v / step) * step - v; };
      adjust(grid(bounds.x(), settings.grid.width()), best_x, dx);
      adjust(grid(bounds.y(), settings.grid.height()), best_y, dy);
    }
    auto align = [&](int id, gfx::Size size) {
      if (id < 0 || document_->MovesWith(id, shape) || document_->MovesWith(shape, id)) return;
      auto other = bounds_for(id, size);
      for (float edge : {bounds.x(), bounds.CenterPoint().x(), bounds.right()})
        for (float target : {other.x(), other.CenterPoint().x(), other.right()}) adjust(target - edge, best_x, dx);
      for (float edge : {bounds.y(), bounds.CenterPoint().y(), bounds.bottom()})
        for (float target : {other.y(), other.CenterPoint().y(), other.bottom()}) adjust(target - edge, best_y, dy);
    };
    if (settings.snap_objects) {
      if (auto it = document_->slide_geometry.find(slide.section); it != document_->slide_geometry.end())
        for (const auto& item : it->second) align(item.shape, item.size);
      if (auto it = document_->slide_pictures.find(slide.section); it != document_->slide_pictures.end())
        for (const auto& item : it->second) align(item.shape, item.image.size);
      for (size_t i = slide.first; i < slide.end; ++i) {
        const auto& block = document_->blocks[i];
        if (i == slide.first || block.shape != document_->blocks[i - 1].shape) align(block.shape, block.bounds.size());
      }
    }
    for (const auto& guide : settings.visible_guides) {
      if (guide.horizontal) {
        for (float edge : {bounds.y(), bounds.CenterPoint().y(), bounds.bottom()}) adjust(guide.position - edge, best_y, dy);
      } else {
        for (float edge : {bounds.x(), bounds.CenterPoint().x(), bounds.right()}) adjust(guide.position - edge, best_x, dx);
      }
    }
    delta += gfx::Vector2d(base::ClampRound(dx), base::ClampRound(dy));
    const auto& matrix = document_->slide_transforms.at(shape);
    if (std::abs(matrix.rc(0, 3) + delta.x()) > 100000 || std::abs(matrix.rc(1, 3) + delta.y()) > 100000) {
      PreviewSlideMove(shape, {});
      return;
    }
    const auto offset = initial + delta;
    PreviewSlideMove(shape, delta);
    if (commit) {
      document_->SetShapeOffset(shape, offset);
      UpdateControls();
    }
  }

  void RefreshSlideFills() {
    for (const auto& [id, frame] : slide_frames_) {
      DisplayShapeOffset(id, document_->SlideOffset(id, document_->shape_offsets));
      auto connector = document_->slide_connections.find(id);
      if (frame.artwork && connector != document_->slide_connections.end())
        frame.artwork->PositionConnector(*document_, connector->second);
      if (frame.artwork && document_->group_first_shape.contains(id))
        frame.artwork->ShowFill({}, selected_shape_ == id);
      const auto fill = document_->shape_fills.find(id);
      if (frame.artwork && fill != document_->shape_fills.end())
        frame.artwork->ShowFill(fill->second, selected_shape_ == id);
    }
  }

  void SelectSlideShape(int shape) {
    if (!document_ || (!document_->shape_fills.contains(shape) && !document_->group_first_shape.contains(shape)) || close_pending_ || (busy_ && !saving_)) return;
    active_.reset();
    typing_.cursor.reset();
    selected_shape_ = shape;
    RefreshSlideFills();
    UpdateControls();
  }

  void ApplyShapeFill(std::optional<uint32_t> rgb) {
    if (!rgb || !selected_shape_ || !document_ || close_pending_ || (busy_ && !saving_)) return;
    document_->SetShapeFill(*selected_shape_, *rgb);
    RefreshSlideFills();
    UpdateControls();
  }

  void ActivateSlideField(size_t i) {
    EnsureSheetField(i, page_)->RequestFocus();
  }

  void ReleaseInactiveSlideFields() {
    if (slide_hosts_.empty()) return;
    for (auto it = fields_.begin(); it != fields_.end();) {
      auto* field = it->second.get();
      auto host = slide_hosts_.find(field->index);
      if (host == slide_hosts_.end() || field->index == active_ || field->HasFocus()) {
        ++it;
        continue;
      }
      it = fields_.erase(it);
      host->second->RemoveChildViewT(field);
      const auto text = document_->blocks[host->first].Text();
      host->second->GetViewAccessibility().SetName(text.empty() ? GetStringUTF16(IDS_CROFFICE_PARAGRAPH) : text);
      host->second->SetFocusBehavior(views::View::FocusBehavior::ALWAYS);
      host->second->SchedulePaint();
    }
  }

  void ChooseCellValue(size_t index, size_t page, const std::u16string& value) {
    if (!document_ || (busy_ && !saving_) || confirm_cell_ || close_pending_) return;
    auto it = fields_.find({index, page});
    if (it == fields_.end() || it->second->GetReadOnly()) return;
    auto* field = it->second.get();
    field->RequestFocus();
    if (!field->HasFocus() || confirm_cell_) return;
    field->before = gfx::Range(0, document_->blocks[index].Text().size());
    field->SetText(value);
    field->SetSelectedRange(gfx::Range(value.size()));
    OnAfterUserAction(field);
    CommitCell();
  }

  size_t BookmarkOffset(const Bookmark& mark) const {
    size_t offset = 0;
    for (const auto& run : document_->blocks[mark.block].runs) {
      if (run.origin >= mark.first_run) break;
      offset += run.text.size();
    }
    return offset;
  }

  bool CanUseCheckbox(size_t id) const {
    return document_ && !busy_ && !close_pending_ && !script_running_ && !document_->opening_viewport &&
           id < document_->checkboxes.size();
  }
  void RefreshCheckbox(size_t id) {
    for (auto& [page, view] : live_pages_) {
      if (auto* box = view->GetViewByID(WordCheckboxButton::ViewId(id))) {
        const auto& form = document_->checkboxes[id];
        if (form.choices && form.choices->text_input) {
          auto* input = static_cast<WordInputField*>(box);
          if (input->GetText() != form.current.text) input->SetText(form.current.text);
        } else static_cast<WordCheckboxButton*>(box)->Refresh(form);
      }
    }
    UpdateControls();
  }
  void NavigateCheckbox(size_t from, bool backwards) {
    if (!CanUseCheckbox(from) || !document_->filling_forms) return;
    if (opening_layout_ || reflow_pending_) Reflow();
    const size_t count = document_->checkboxes.size();
    size_t id = from;
    for (size_t n = 0; n < count; ++n) {
      id = (id + (backwards ? count - 1 : 1)) % count;
      const auto& field = document_->checkboxes[id];
      if (!field.current.enabled || (!field.fillable && (!field.choices || field.choices->dropdown || field.choices->text_input))) continue;
      const size_t block = document_->BookmarkBlock({field.source_block, 0});
      if (block >= document_->blocks.size()) continue;
      const size_t first = PageForBlock(block, 0), last = PageForBlock(block, document_->blocks[block].Text().size());
      for (size_t page = first; page <= last; ++page) {
        EnsureWordPage(page);
        auto* sheet = live_pages_.at(page).get();
        sheet->DeprecatedLayoutImmediately();
        if (auto* box = sheet->GetViewByID(WordCheckboxButton::ViewId(id))) {
          box->ScrollRectToVisible(box->GetLocalBounds());
          box->RequestFocus();
          return;
        }
      }
    }
  }
  void EditFormText(size_t id, const std::u16string& text) {
    if (!CanUseCheckbox(id)) return;
    auto value = document_->checkboxes[id].current;
    value.text = text;
    if (document_->SetCheckbox(id, std::move(value))) RefreshCheckbox(id);
  }
  void SelectFormEntry(size_t id, size_t selection) {
    if (!CanUseCheckbox(id) || !FinishComposition()) return;
    auto value = document_->checkboxes[id].current;
    value.selection = selection;
    if (document_->SetCheckbox(id, value)) RefreshCheckbox(id);
  }
  void ActivateCheckbox(size_t id) {
    if (!CanUseCheckbox(id) || !FinishComposition()) return;
    auto value = document_->checkboxes[id].current;
    if (document_->filling_forms || document_->checkboxes[id].choices) {
      value.checked = !value.value();
      if (document_->SetCheckbox(id, value)) RefreshCheckbox(id);
      return;
    }
    ui::DialogModel::Builder dialog;
    dialog.SetTitle(GetStringUTF16(IDS_CROFFICE_CHECKBOX_PROPERTIES));
    dialog.AddCheckbox(kDefaultChecked, ui::DialogModelLabel(IDS_CROFFICE_DEFAULT_CHECKED),
                       ui::DialogModelCheckbox::Params().SetIsChecked(value.default_checked));
    dialog.AddCheckbox(kFieldEnabled, ui::DialogModelLabel(IDS_CROFFICE_FIELD_ENABLED),
                       ui::DialogModelCheckbox::Params().SetIsChecked(value.enabled));
    dialog.AddOkButton(base::BindOnce(&EditorView::SaveCheckboxProperties, weak_.GetWeakPtr(),
                                      id, document_->snapshot, dialog.model()));
    dialog.AddCancelButton(base::DoNothing());
    auto modal = views::BubbleDialogModelHost::CreateModal(dialog.Build(), ui::mojom::ModalType::kWindow);
    views::DialogDelegate::CreateDialogWidget(std::move(modal), GetWidget()->GetNativeWindow(),
                                             GetWidget()->GetNativeView())->Show();
  }
  void SaveCheckboxProperties(size_t id, std::shared_ptr<const PackageData> snapshot, ui::DialogModel* dialog) {
    if (!CanUseCheckbox(id) || document_->snapshot != snapshot || document_->filling_forms) return;
    auto value = document_->checkboxes[id].current;
    value.default_checked = dialog->GetCheckboxByUniqueId(kDefaultChecked)->is_checked();
    value.enabled = dialog->GetCheckboxByUniqueId(kFieldEnabled)->is_checked();
    if (document_->SetCheckbox(id, value)) RefreshCheckbox(id);
  }

  std::unique_ptr<views::View> WordPicture(const InlinePicture& picture, gfx::Rect bounds) {
    if (!picture.diagram) {
      auto view = std::make_unique<OfficePictureView>(picture, *pictures_);
      view->SetBoundsRect(bounds);
      return view;
    }
    const auto& source = *picture.diagram;
    auto host = std::make_unique<views::View>();
    host->SetMirrored(false);
    host->SetUseDefaultFillLayout(false);
    host->SetCanProcessEventsWithinSubtree(false);
    host->SetBoundsRect(bounds);
    host->SetPaintToLayer();
    host->layer()->SetFillsBoundsOpaquely(false);
    host->layer()->SetMasksToBounds(true);
    auto* slide = host->AddChildView(CreateSlide(source, BlockPage{0, 0, source.blocks.size()}, true));
    slide->SetBounds(0, 0, source.paper_width, source.paper_height);
    gfx::Transform scale;
    scale.Scale(double(bounds.width()) / source.paper_width, double(bounds.height()) / source.paper_height);
    slide->SetTransform(scale);
    return host;
  }

  views::View* AddInlineParagraph(views::View* host, const Block& block, const WordMetrics& metrics,
                                  gfx::Rect slice) {
    auto* view = host->AddChildView(std::make_unique<InlineParagraphView>(metrics.inline_layout, *document_, block,
        base::BindRepeating(&EditorView::FollowBookmark, weak_.GetWeakPtr())));
    for (size_t j = 0; j < metrics.picture_bounds.size(); ++j) {
      const auto& bounds = metrics.picture_bounds[j];
      if (!slice.Intersects(bounds)) continue;
      const auto& image = block.pictures[j];
      if (image.comment) {
        auto* button = view->AddChildView(views::CreateVectorImageButtonWithNativeTheme(
            views::Button::PressedCallback(), vector_icons::kChatIcon, 14));
        button->SetCallback(base::BindRepeating(&EditorView::OpenComment, weak_.GetWeakPtr(), image.comment_id, image.comment));
        auto label = GetStringUTF16(IDS_AX_ROLE_COMMENT);
        if (!image.description.empty()) label += u" — " + image.description;
        button->SetTooltipText(label);
        button->GetViewAccessibility().SetName(label);
        button->SetBoundsRect(bounds);
      } else if (image.form_choices && image.form_choices->text_input) {
        const size_t id = image.checkbox_id;
        const auto* form = id < document_->checkboxes.size() ? &document_->checkboxes[id] : nullptr;
        auto* input = view->AddChildView(std::make_unique<WordInputField>(*image.form_choices,
            base::BindRepeating(&EditorView::EditFormText, weak_.GetWeakPtr(), id),
            base::BindRepeating(&EditorView::NavigateCheckbox, weak_.GetWeakPtr(), id),
            base::BindRepeating(&EditorView::History, weak_.GetWeakPtr())));
        if (form) input->SetID(WordCheckboxButton::ViewId(id));
        input->SetReadOnly(!form || !document_->filling_forms || !form->fillable || !form->current.enabled);
        if (input->GetReadOnly()) input->SetFocusBehavior(views::View::FocusBehavior::NEVER);
        input->SetText(form ? form->current.text : image.form_choices->labels.front());
        input->SetBackgroundColor(image.form_shading ? kWordFormShade : SK_ColorTRANSPARENT);
        if (!image.description.empty()) input->GetViewAccessibility().SetName(image.description);
        input->SetBoundsRect(bounds);
      } else if (image.checkbox_id < document_->checkboxes.size()) {
        const size_t id = image.checkbox_id;
        auto* box = view->AddChildView(std::make_unique<WordCheckboxButton>(id, document_->filling_forms, image.form_shading,
            base::BindRepeating(&EditorView::ActivateCheckbox, weak_.GetWeakPtr(), id),
            base::BindRepeating(&EditorView::NavigateCheckbox, weak_.GetWeakPtr(), id),
            base::BindRepeating(&EditorView::SelectFormEntry, weak_.GetWeakPtr(), id), SK_ColorBLACK | image.rule_rgb));
        box->GetViewAccessibility().SetName(image.description.empty() ? GetStringUTF16(
            image.form_choices && image.form_choices->dropdown ? IDS_AX_ROLE_COMBO_BOX : IDS_AX_ROLE_CHECK_BOX) : image.description);
        box->Refresh(document_->checkboxes[id]);
        box->SetBoundsRect(bounds);
      } else if (image.checkbox) {
        auto* box = view->AddChildView(std::make_unique<views::View>());
        box->SetCanProcessEventsWithinSubtree(false);
        if (image.form_choices && image.form_choices->dropdown) {
          box->GetViewAccessibility().SetRole(ax::mojom::Role::kComboBoxSelect);
          box->GetViewAccessibility().SetValue(image.form_choices->labels[image.form_selection]);
        } else {
          box->GetViewAccessibility().SetRole(ax::mojom::Role::kCheckBox);
          box->GetViewAccessibility().SetCheckedState(*image.checkbox ? ax::mojom::CheckedState::kTrue : ax::mojom::CheckedState::kFalse);
        }
        box->GetViewAccessibility().SetReadOnly(true);
        if (!image.description.empty()) box->GetViewAccessibility().SetName(image.description);
        if (image.form_choices) box->SetBackground(std::make_unique<WordFormTextBackground>(
            image.form_choices, image.form_selection, SK_ColorBLACK | image.rule_rgb, image.form_shading));
        else box->SetBackground(std::make_unique<FormCheckboxBackground>(*image.checkbox, SK_ColorBLACK | image.rule_rgb, image.form_shading));
        box->SetBoundsRect(bounds);
      } else if (image.matrix) {
        auto* formula = view->AddChildView(std::make_unique<views::View>());
        formula->SetCanProcessEventsWithinSubtree(false);
        formula->GetViewAccessibility().SetRole(ax::mojom::Role::kMath);
        formula->GetViewAccessibility().SetName(image.description);
        formula->SetBackground(std::make_unique<MatrixBackground>(image.matrix));
        formula->SetBoundsRect(bounds);
      } else if (image.note_rule != InlinePicture::NoteRule::kNone) {
        auto* line = view->AddChildView(std::make_unique<views::View>());
        line->SetCanProcessEventsWithinSubtree(false);
        line->GetViewAccessibility().SetIsIgnored(true);
        line->SetBackground(views::CreateSolidBackground(SK_ColorBLACK | image.rule_rgb));
        line->SetBounds(bounds.x(), bounds.CenterPoint().y(), bounds.width(), 1);
      } else {
        view->AddChildView(WordPicture(image, bounds));
      }
    }
    return view;
  }

  WordPagination::StoryMeasure StoryMeasurer() {
    static_story_heights_.clear();
    return base::BindRepeating(&EditorView::MeasurePageStory, base::Unretained(this));
  }

  int MeasurePageStory(const BlockPage& layout, size_t page, bool header) {
    const auto part = StoryPart(layout, header);
    const auto story = document_->word_stories.find(part);
    if (story == document_->word_stories.end()) return 0;
    const auto key = std::tuple(layout.section, part, bool(page % 2), bool(layout.number.value % 2));
    if (const auto it = static_story_heights_.find(key); it != static_story_heights_.end()) return it->second;
    auto number = layout.number;
    if (layout.section < section_page_counts_.size()) number.section_pages = section_page_counts_[layout.section];
    // During pagination the new page has no body range yet. The previous pass
    // supplies its range until the new pieces have been placed.
    const auto& range = layout.first > layout.end && page < pages_.size() &&
        pages_[page].section == layout.section ? pages_[page] : layout;
    const int height = LayoutPageStory(nullptr, layout, number, page, header, range.first, range.end);
    if (std::ranges::none_of(story->second, [](const Block& block) {
          return std::ranges::any_of(block.runs, [](const Run& run) { return !run.field_code.empty(); });
        })) static_story_heights_.emplace(key, height);
    return height;
  }

  views::View* AddStorySpan(WordPageView* sheet, const Block& block, const WordPageNumber& number,
                            const WordSection& section, int available,
                            bool natural_width, gfx::Size& size) {
    if (block.pictures.empty()) {
      if (!sheet) {
        auto runs = block.runs;
        if (auto count = PageCount()) {
          for (auto& run : runs)
            if (document_->reliable_page_fields || (document_->updated_contents && run.toc_page) || run.dirty_page_field || run.sequence_result || run.text_reference || run.section_field == Run::SectionField::kNumber)
              run.text = PageFieldText(run, number, *count, references_);
        }
        WordFieldLayout field(block, std::move(runs));
        size = field.MeasureSpan(available, natural_width);
        return nullptr;
      }
      auto* view = sheet->AddPageText(sheet, block, number, PageCount(), references_);
      if (block.paragraph_fill) view->SetBackground(std::make_unique<WordShadingBackground>(*block.paragraph_fill));
      size = view->MeasureStorySpan(available, natural_width);
      return view;
    }
    if (sheet) sheet->TrackPageFields(block);
    WordMetrics metrics;
    if (auto count = PageCount()) {
      for (size_t i = 0; i < block.runs.size(); ++i) {
        const auto& run = block.runs[i];
        if (!run.field_code.empty() && (document_->reliable_page_fields || (document_->updated_contents && run.toc_page) || run.dirty_page_field || run.sequence_result || run.text_reference || run.section_field == Run::SectionField::kNumber))
          metrics.field_values[i] = PageFieldText(run, number, *count, references_);
      }
    }
    MeasureInlineParagraph(block, {}, available, section.paper_height, metrics);
    size = gfx::Size(natural_width ? std::clamp(metrics.text_width, 1, available) : available,
                     metrics.lines.back().bottom);
    if (!sheet) return nullptr;
    auto* view = AddInlineParagraph(sheet, block, metrics, gfx::Rect(size));
    if (block.paragraph_fill) view->SetBackground(std::make_unique<WordShadingBackground>(*block.paragraph_fill));
    return view;
  }

  PageText* AddListMarker(WordPageView* sheet, views::View* host, const Block& block,
                          size_t page, int left, int top) {
    Block marker;
    marker.line = block.line;
    marker.line_rule = block.line_rule;
    marker.word_grid = block.word_grid;
    marker.compression = block.compression;
    marker.balance_space_width = block.balance_space_width;
    marker.embedded_fonts = block.embedded_fonts;
    marker.snap_lines = block.snap_lines;
    marker.runs.push_back(block.list_marker);
    auto rect = WordMarkerBounds(block);
    rect.Offset(left, top);
    auto* label = sheet->AddPageText(host, marker, pages_[page].number, PageCount(), references_);
    label->SetCanProcessEventsWithinSubtree(false);
    rect.set_height(label->HeightForWidth(std::max(1, rect.width())));
    label->SetBoundsRect(rect);
    return label;
  }

  int AddPositionedStoryText(WordPageView* sheet, size_t page, const WordPageNumber& number, const Block& block,
                            const WordSection& section, int top, std::vector<views::View*>& lines) {
    using Alignment = WordPositionTab::Alignment;
    const int margin_left = section.LeftMargin(number.value);
    const int margin_right = section.paper_width - section.RightMargin(number.value);
    const int indent_left = margin_left + WordSideIndent(block, false) + WordMirrorOffset(block, page);
    const int indent_right = margin_right - WordSideIndent(block, true) + WordMirrorOffset(block, page);
    Block span;
    span.mark = block.mark;
    span.word_grid = block.word_grid;
    span.compression = block.compression;
    span.balance_space_width = block.balance_space_width;
    span.embedded_fonts = block.embedded_fonts;
    span.justify_soft_breaks = block.justify_soft_breaks;
    span.snap_lines = block.snap_lines;
    span.line = block.line;
    span.line_rule = block.line_rule;
    span.tabs = block.tabs;
    span.default_tab = block.default_tab;
    span.decimal_symbol = block.decimal_symbol;
    span.right_tab = block.right_tab;
    span.right_leader = block.right_leader;
    span.bidi = block.bidi;
    int row_top = top;
    int row_height = 0;
    int previous_end = indent_left + block.first_indent;
    size_t first = 0, first_picture = 0;
    for (size_t i = 0; i <= block.position_tabs.size(); ++i) {
      const size_t end = i < block.position_tabs.size() ? block.position_tabs[i].before_run : block.runs.size();
      const size_t picture_end = i < block.position_tabs.size() ? block.position_tabs[i].before_picture : block.pictures.size();
      const auto* tab = i ? &block.position_tabs[i - 1] : nullptr;
      const bool empty = first == end && first_picture == picture_end;
      if (empty && !tab) continue;
      span.pictures.assign(block.pictures.begin() + first_picture, block.pictures.begin() + picture_end);
      for (auto& picture : span.pictures) picture.before_run -= first;
      first_picture = picture_end;
      span.runs.assign(block.runs.begin() + first, block.runs.begin() + end);
      first = end;
      span.link_targets.clear();
      for (auto& run : span.runs) {
        if (run.bookmark_link < 0) continue;
        span.link_targets.push_back(block.link_targets[run.bookmark_link]);
        run.bookmark_link = static_cast<int>(span.link_targets.size() - 1);
      }
      bool indent = !tab || tab->relative_to_indent;
      int left = indent ? indent_left : margin_left;
      int right = indent ? indent_right : margin_right;
      if (!tab) left += block.first_indent;
      gfx::Size size;
      views::View* view = nullptr;
      if (empty) size.set_height(BlockFont(span).GetHeight());
      else view = AddStorySpan(sheet, span, number, section, std::max(1, right - left), true, size);
      auto alignment = tab ? tab->alignment : Alignment::kLeft;
      if (!tab && block.DisplayAlignment() == "center") alignment = Alignment::kCenter;
      if (!tab && block.DisplayAlignment() == "right") alignment = Alignment::kRight;
      const int free = std::max(0, right - left - size.width());
      int x = left;
      if (alignment == Alignment::kCenter) x += free / 2;
      if (alignment == Alignment::kRight) x += free;
      if (row_height && x < previous_end) {
        row_top += row_height;
        row_height = 0;
        previous_end = left;
      }
      if (sheet && tab && tab->leader != ParagraphFormat::TabStop::Leader::kNone && x > previous_end) {
        auto* ink = sheet->AddChildView(std::make_unique<views::View>());
        ink->SetCanProcessEventsWithinSubtree(false);
        ink->GetViewAccessibility().SetIsIgnored(true);
        const auto font = BlockFont(span);
        ink->SetBackground(std::make_unique<PositionedTabLeader>(tab->leader, font,
            SK_ColorBLACK | span.mark.rgb.value_or(0)));
        ink->SetBounds(previous_end, row_top, x - previous_end, font.GetHeight());
        lines.push_back(ink);
      }
      if (view) {
        view->SetBounds(x, row_top, size.width(), size.height());
        lines.push_back(view);
      }
      previous_end = x + size.width();
      row_height = std::max(row_height, size.height());
    }
    return row_top - top + row_height;
  }

  std::string StoryPart(const BlockPage& layout, bool header) const {
    const auto& section = document_->word_sections[layout.section];
    const auto& stories = header ? section.headers : section.footers;
    const char* key = layout.first_in_section && section.title_page ? "first" :
                      document_->even_headers && layout.number.value % 2 == 0 ? "even" : "default";
    auto story = stories.find(key);
    return story == stories.end() ? std::string() : story->second;
  }

  views::View* AddFloatingPicture(WordPageView* sheet, const FloatingPicture& picture, gfx::Rect bounds) {
    return sheet->AddChildView(WordPicture(picture.image, bounds));
  }

  int LayoutPageStory(WordPageView* sheet, const BlockPage& layout, const WordPageNumber& number, size_t page, bool header,
                      size_t first, size_t end) {
    const auto& section = document_->word_sections[layout.section];
    auto content = document_->word_stories.find(StoryPart(layout, header));
    if (content == document_->word_stories.end()) return 0;
    int width = section.paper_width - section.margin_left - section.margin_right;
    int height = 0;
    std::vector<views::View*> lines;
    std::vector<std::pair<const FloatingPicture*, int>> pictures;
    for (size_t i = 0; i < content->second.size(); ++i) {
      const auto& original = content->second[i];
      std::optional<Block> local;
      auto grid = section.GridFor(original.column >= 0);
      if (original.word_grid != grid) {
        local = original;
        local->word_grid = grid;
      }
      for (size_t r = 0; r < original.runs.size(); ++r) {
        const auto& run = original.runs[r];
        if (first > end || !run.caption || !run.caption->style_ref || run.caption->locked) continue;
        if (!local) local = original;
        local->runs[r].sequence_result = document_->StyleReference(run, first, end).value_or(run.text);
      }
      const auto& block = local ? *local : original;
      const auto spacing = WordParagraphSpacing(content->second, i);
      if (sheet) {
        for (const auto& object : original.floating_pictures) pictures.emplace_back(&object, height);
      }
      height += spacing.top();
      if (sheet && !block.list_marker.text.empty())
        lines.push_back(AddListMarker(sheet, sheet, block, page, section.LeftMargin(number.value) + WordMirrorOffset(block, page), height));
      if (block.position_tabs.empty()) {
        int inset = WordSideIndent(block, false);
        if (block.list_marker.text.empty()) inset += std::min(0, block.first_indent);
        int available = std::max(1, width - inset - WordSideIndent(block, true));
        gfx::Size size;
        auto* view = AddStorySpan(sheet, block, number, section, available, false, size);
        if (view) {
          view->SetBounds(section.LeftMargin(number.value) + inset + WordMirrorOffset(block, page), height, size.width(), size.height());
          lines.push_back(view);
        }
        height += size.height();
      } else {
        height += AddPositionedStoryText(sheet, page, number, block, section, height, lines);
      }
      height += spacing.bottom();
    }
    if (!sheet) return height;
    int y = header ? section.header_distance : section.paper_height - section.footer_distance - height;
    std::stable_sort(pictures.begin(), pictures.end(), [](auto a, auto b) { return a.first->order < b.first->order; });
    size_t behind = 0;
    for (const auto& [object, anchor] : pictures) {
      auto bounds = object->Bounds(section, number.value, section.ColumnBounds(0), y + anchor);
      if (auto* view = AddFloatingPicture(sheet, *object, bounds)) {
        view->SetID(header ? kHeaderViewId : kFooterViewId);
        if (object->behind) sheet->ReorderChildView(view, behind++);
      }
    }
    for (auto* view : lines) {
      view->SetY(y + view->y());
      view->SetID(header ? kHeaderViewId : kFooterViewId);
    }
    return height;
  }

  static constexpr int kHeaderViewId = -20;
  static constexpr int kFooterViewId = -21;

  void MarkCommentPiece(views::View* view, size_t i) {
    const auto& block = document_->blocks[i];
    size_t first = 0, end = 0;
    if (selected_comment_) {
      const auto& [start, finish] = *selected_comment_;
      if (start.block <= block.source_index && block.source_index <= finish.block) {
        first = block.source_index == start.block ? start.first_run : 0;
        end = block.source_index == finish.block ? finish.first_run : SIZE_MAX;
        if (end < first) end = first;
      }
    }
    if (auto* field = views::AsViewClass<ParagraphField>(view))
      field->SetCommentRange({BookmarkOffset({i, first}), BookmarkOffset({i, end})});
    else if (auto* text = views::AsViewClass<PageText>(view)) text->SetCommentRuns(first, end);
    else if (auto* paragraph = views::AsViewClass<InlineParagraphView>(view)) paragraph->SetCommentRuns(first, end);
  }

  void UpdateCommentPieces(views::View* root) {
    for (views::View* child : root->children()) {
      if (child->GetID() > 0 && size_t(child->GetID()) <= document_->blocks.size() &&
          (views::IsViewClass<ParagraphField>(child) || views::IsViewClass<PageText>(child) ||
           views::IsViewClass<InlineParagraphView>(child))) MarkCommentPiece(child, child->GetID() - 1);
      else UpdateCommentPieces(child);
    }
  }

  void OpenComment(std::string id, std::shared_ptr<const WordCommentThread> thread) {
    const auto epoch = ++comment_epoch_;
    selected_comment_.reset();
    auto found = document_->comment_ranges.find(id);
    if (found != document_->comment_ranges.end()) {
      const auto& range = found->second;
      // A lone boundary identifies a point anchor in the document.
      selected_comment_.emplace(range.start ? *range.start : *range.end, range.end ? *range.end : *range.start);
      const auto& mark = selected_comment_->first;
      const size_t block = document_->BookmarkBlock(mark);
      if (block < document_->blocks.size() && block < locations_.size() && !locations_[block].empty()) {
        const size_t page = PageForBlock(block, BookmarkOffset({block, mark.first_run}));
        EnsureWordPage(page);
        auto* sheet = live_pages_.at(page).get();
        if (auto* target = sheet->GetViewByID(static_cast<int>(block + 1)))
          target->ScrollRectToVisible(target->GetLocalBounds());
      }
    }
    for (auto& [index, page] : live_pages_) UpdateCommentPieces(page);
    ShowWordComments(scroll_, std::move(thread), base::BindOnce([](base::WeakPtr<EditorView> self, size_t epoch) {
      if (!self || epoch != self->comment_epoch_) return;
      self->selected_comment_.reset();
      for (auto& [index, page] : self->live_pages_) self->UpdateCommentPieces(page);
    }, weak_.GetWeakPtr(), epoch));
  }

  void FieldResultFocused() {
    active_.reset();
    UpdateControls();
  }

  std::unique_ptr<WordPageView> CreateWordSheet(size_t page) {
    auto sheet = std::make_unique<WordPageView>(*document_,
        base::BindRepeating(&EditorView::FollowBookmark, weak_.GetWeakPtr()),
        base::BindRepeating(&EditorView::FieldResultFocused, weak_.GetWeakPtr()), pages_[page]);
    sheet->SetUseDefaultFillLayout(false);
    sheet->SetPaintToLayer();
    sheet->layer()->SetMasksToBounds(true);
    sheet->SetBackground(views::CreateSolidBackground(SK_ColorWHITE));
    const auto& layout = pages_[page];
    auto artwork = pages_[page].pictures;
    std::stable_sort(artwork.begin(), artwork.end(), [&](const auto& a, const auto& b) {
      return document_->blocks[a.block].floating_pictures[a.index].order < document_->blocks[b.block].floating_pictures[b.index].order;
    });
    auto draw_pictures = [&](bool behind) {
      for (const auto& item : artwork) {
        const auto& object = document_->blocks[item.block].floating_pictures[item.index];
        if (object.behind == behind) AddFloatingPicture(sheet.get(), object, item.bounds);
      }
    };
    draw_pictures(true);
    for (const auto& piece : pages_[page].pieces) {
      const size_t i = piece.block;
      const auto& block = document_->blocks[i];
      if (!piece.source_y && !piece.text_start && !block.polygons.empty()) sheet->AddArtwork(block, piece.bounds);
      views::View* host = sheet.get();
      gfx::Rect bounds = piece.bounds;
      if (piece.source_y || piece.bounds.height() < piece.source_height) {
        host = sheet->AddChildView(std::make_unique<views::View>());
        host->SetUseDefaultFillLayout(false);
        host->SetBoundsRect(bounds);
        host->SetPaintToLayer();
        host->layer()->SetMasksToBounds(true);
        host->layer()->SetFillsBoundsOpaquely(false);
        bounds = gfx::Rect(0, -piece.source_y, bounds.width(), piece.source_height);
      }
      views::View* view;
      const bool slice = piece.text_end != SIZE_MAX;
      const bool partial = slice && (piece.ellipsis || piece.text_start || piece.text_end != block.Text().size());
      Block fragment;
      if (partial) fragment = WordFragment(block, piece.text_start, piece.text_end);
      if (piece.ellipsis) fragment.runs.back().text += u'…';
      const Block& display = partial ? fragment : block;
      auto insets = WordInsets(*document_, i);
      if (piece.text_start) insets.set_top(0);
      if (partial && piece.text_end < block.Text().size()) insets.set_bottom(0);
      if (slice && !display.pictures.empty()) {
        WordMetrics metrics;
        const auto& sec = document_->word_sections[block.section];
        for (size_t r = 0; r < display.runs.size(); ++r) {
          auto it = metrics_[i].field_values.find(display.runs[r].origin);
          if (it != metrics_[i].field_values.end()) metrics.field_values[r] = it->second;
        }
        MeasureInlineParagraph(display, insets, bounds.width(), sec.paper_height - sec.margin_top - sec.margin_bottom, metrics);
        sheet->TrackPageFields(display);
        view = AddInlineParagraph(host, display, metrics, gfx::Rect(bounds.size()));
      } else if (!slice && !block.pictures.empty()) {
        sheet->TrackPageFields(block);
        view = AddInlineParagraph(host, block, metrics_[i], gfx::Rect(0, piece.source_y, bounds.width(), piece.bounds.height()));
      } else if (block.floating_text || std::ranges::any_of(block.runs, [](const Run& r) { return !r.field_code.empty(); })) {
        auto number = pages_[page].number;
        const auto count = PageCount();
        number.section_number = block.section + 1;
        if (count) number.section_pages = section_page_counts_[block.section];
        auto* result = sheet->AddPageText(host, display, number, count, references_);
        if (block.floating_text && block.paragraph_fill) result->SetBackground(std::make_unique<WordShadingBackground>(*block.paragraph_fill));
        result->SetBorder(views::CreateEmptyBorder(insets));
        view = result;
      } else {
        auto* field = AddField(host, i, page, true);
        const int mirror = WordMirrorOffset(block, page);
        if (mirror && !block.floating_text && !piece.source_y && bounds == piece.bounds) {
          bounds.Offset(-mirror, 0);
          insets.set_left(insets.left() + mirror);
          insets.set_right(insets.right() - mirror);
          field->SetBorder(views::CreateEmptyBorder(insets));
        }
        if (partial) {
          field->SetBorder(views::CreateEmptyBorder(insets));
          field->SetFragment(piece.text_start, piece.text_end);
          fragments_[{i, page, piece.text_start}] = field;
        }
        if (!artwork.empty() && !block.cell_fill) field->SetBackgroundColor(SK_ColorTRANSPARENT);
        if (piece.repeated) {
          field->SetReadOnly(true);
          field->SetCanProcessEventsWithinSubtree(false);
          field->SetFocusBehavior(views::View::FocusBehavior::NEVER);
        }
        view = field;
      }
      view->SetID(static_cast<int>(i + 1));
      if (selected_comment_) MarkCommentPiece(view, i);
      view->SetBoundsRect(bounds);
      if (!piece.source_y && !piece.text_start && !block.list_marker.text.empty())
        AddListMarker(sheet.get(), host, block, page, host == sheet.get() ? piece.bounds.x() : bounds.x(), bounds.y() + WordInsets(*document_, i).top());
    }
    if (!pages_[page].cell_borders.empty())
      sheet->AddChildView(std::make_unique<TableGridView>(pages_[page].cell_borders));
    if (!layout.footnotes.empty()) {
      const auto& section = document_->word_sections[layout.section];
      const int bottom_group = layout.footnote_height - layout.beneath_note_height;
      const int bottom_top = section.paper_height - layout.body_bottom - bottom_group;
      const int beneath_top = std::min(layout.body_top + layout.body_extent, bottom_top - layout.beneath_note_height);
      for (const auto& piece : layout.footnotes) {
        const int top = piece.beneath_text ? beneath_top : bottom_top;
        const Block& note = document_->footnote_paragraphs[piece.block];
        const auto spacing = WordParagraphSpacing(document_->footnote_paragraphs, piece.block);
        auto* clip = sheet->AddChildView(std::make_unique<views::View>());
        clip->SetUseDefaultFillLayout(false);
        auto bounds = piece.bounds;
        bounds.Offset(0, top);
        clip->SetBoundsRect(bounds);
        if (!note.pictures.empty()) {
          WordMetrics metrics;
          MeasureInlineParagraph(note, spacing,
              bounds.width(), layout.BodyHeight(), metrics);
          auto* view = AddInlineParagraph(clip, note, metrics, gfx::Rect(0, piece.source_y, bounds.width(), bounds.height()));
          if (note.paragraph_fill) view->SetBackground(std::make_unique<WordShadingBackground>(*note.paragraph_fill));
          view->SetBounds(0, -piece.source_y, bounds.width(), piece.source_height);
          continue;
        }
        auto* text = sheet->AddPageText(clip, note, layout.number, PageCount(), references_);
        if (note.paragraph_fill) text->SetBackground(std::make_unique<WordShadingBackground>(*note.paragraph_fill));
        text->SetBounds(0, spacing.top() - piece.source_y, bounds.width(),
                        piece.source_height - spacing.height());
      }
    }
    if (!document_->hide_word_page_space) {
      LayoutPageStory(sheet.get(), layout, layout.number, page, true, layout.first, layout.end);
      LayoutPageStory(sheet.get(), layout, layout.number, page, false, layout.first, layout.end);
    }
    draw_pictures(false);
    sheet->AddFrontPageBorder();
    return sheet;
  }

  void SizePictureMarker(views::View* slot, const Block& block, int gap) {
    const auto size = SlideMarkerSize(block);
    const int width = std::max(gap, size.width());
    slot->SetPreferredSize(gfx::Size(width, size.height()));
    if (!slot->children().empty())
      slot->children().front()->SetBounds(block.slide_rtl.value_or(false) ? width - size.width() : 0, 0, size.width(), size.height());
  }

  views::View* AddPictureMarker(views::View* parent, const Block& block, int gap) {
    const auto& picture = *block.slide_bullet_image;
    auto* slot = parent->AddChildView(std::make_unique<views::View>());
    slot->SetUseDefaultFillLayout(false);
    slot->SetMirrored(false);
    slot->AddChildView(std::make_unique<OfficePictureView>(picture, *pictures_));
    SizePictureMarker(slot, block, gap);
    return slot;
  }

  // Text stays bound to the source paragraph even when a column break falls
  // inside a run. Each field edits its own UTF-16 slice of that paragraph.
  SlideParagraphView::Follow PlaybackLink(bool playing) {
    return playing ? base::BindRepeating(&EditorView::FollowSlideLink, weak_.GetWeakPtr(), true) : SlideParagraphView::Follow();
  }
  void AddSlideColumns(views::View* box, size_t first, base::span<const Block> body, bool thumbnail = false, bool playing = false) {
    const auto& shape = body.front();
    const auto area = box->GetLocalBounds();
    int columns = std::clamp(shape.slide_columns, 1, std::max(1, area.width()));
    int gap = columns > 1 ? std::min(shape.slide_column_gap, (area.width() - columns) / (columns - 1)) : 0;
    const int stripe_width = std::max(1, (area.width() - (columns - 1) * gap) / columns);
    int width = stripe_width;
    if (shape.slide_anchor_center) {
      width = 1;
      for (const auto& block : body) {
        auto text = gfx::RenderText::CreateRenderText();
        text->SetFontList(BlockFont(block));
        text->SetMultiline(true);
        text->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
        const int marker = HasSlideMarker(block) ? std::max(0, block.first_indent + SlideMarkerSize(block).width()) : 0;
        const int inset = marker + block.left_indent + block.right_indent;
        text->SetDisplayRect(gfx::Rect(std::max(1, stripe_width - inset), 100000));
        text->SetText(block.Text());
        StyleRuns(text.get(), block, block.runs);
        width = std::max(width, text->GetStringSize().width() + inset);
      }
      if (shape.wrap_text_in_shape) width = std::min(width, stripe_width);
    }
    int column = 0, y = 0;
    std::vector<std::pair<views::View*, int>> positioned;
    std::vector<int> heights(columns);
    for (size_t p = 0; p < body.size(); ++p) {
      const auto& block = body[p];
      const bool rtl = block.slide_rtl.value_or(false);
      const int lead = rtl ? block.right_indent : block.left_indent;
      const int trail = rtl ? block.left_indent : block.right_indent;
      const bool bullet = HasSlideMarker(block);
      const int marker_x = std::max(0, lead + block.first_indent);
      const auto marker_size = bullet ? SlideMarkerSize(block) : gfx::Size();
      const int marker_width = marker_size.width();
      const int indent = bullet ? std::max(lead, marker_x + marker_width) : lead;
      const int text_width = std::max(1, width - indent - trail);
      const auto spacing = SlideParagraphSpacing(block, text_width, !p, p + 1 == body.size());
      auto render = gfx::RenderText::CreateRenderText();
      render->SetFontList(BlockFont(block));
      render->SetMultiline(true);
      render->SetCursorEnabled(true);
      render->SetVerticalAlignment(gfx::ALIGN_TOP);
      render->SetWordWrapBehavior(gfx::WRAP_LONG_WORDS);
      render->SetText(block.Text());
      render->SetDisplayRect(gfx::Rect(text_width, 100000));
      StyleRuns(render.get(), block, block.runs);
      const int full = std::max(1, render->GetStringSize().height());
      const size_t count = std::max<size_t>(1, render->GetNumLines());
      auto line_y = [&](size_t n) { return n == count ? full : render->GetLineOffset(n).y(); };
      size_t line = 0;
      while (line < count) {
        const int before = line ? 0 : spacing.top();
        if (y && y + before + line_y(line + 1) - line_y(line) > area.height() && column + 1 < columns) {
          ++column;
          y = 0;
        }
        y += before;
        size_t end = line + 1;
        while (end < count && (column + 1 == columns || y + line_y(end + 1) - line_y(line) <= area.height())) ++end;
        int stripe = shape.slide_rtl_columns ? columns - 1 - column : column;
        const int x = area.x() + stripe * (stripe_width + gap) + (stripe_width - width) / 2;
        const int height = std::max(1, line_y(end) - line_y(line));
        const size_t from = line ? render->GetTextIndexOfLine(line) : 0;
        const size_t to = end == count ? render->text().size() : render->GetTextIndexOfLine(end);
        views::View* fragment;
        if (thumbnail) {
          fragment = box->AddChildView(std::make_unique<views::View>());
          fragment->SetUseDefaultFillLayout(false);
          auto* text = fragment->AddChildView(std::make_unique<SlideParagraphView>(block, base::RepeatingClosure(), PlaybackLink(playing)));
          text->SetBounds(0, -line_y(line), text_width, full);
        } else {
          auto* field = AddField(box, first + p, page_, false);
          field->SetFragment(from, to);
          fragments_[{first + p, page_, from}] = field;
          if (block.slide_fixed && block.link_targets.empty()) {
            field->SetReadOnly(true);
            field->SetFocusBehavior(views::View::FocusBehavior::NEVER);
            field->SetCanProcessEventsWithinSubtree(false);
          }
          fragment = field;
        }
        fragment->SetBounds(x + (rtl ? trail : indent), area.y() + y, text_width, height);
        MaskEntrance(fragment, block.section, block.shape, first + p - block.slide_body, playing);
        positioned.emplace_back(fragment, column);
        if (!line && bullet) {
          views::View* mark;
          if (block.slide_bullet_image) mark = AddPictureMarker(box, block, 0);
          else {
            auto* label = box->AddChildView(std::make_unique<views::Label>(block.list_marker.text));
            UpdateSlideMarker(label, block);
            mark = label;
          }
          const int marker_height = mark->GetPreferredSize().height();
          mark->SetBounds(x + (rtl ? width - marker_x - marker_width : marker_x), area.y() + y, marker_width, marker_height);
          MaskEntrance(mark, block.section, block.shape, first + p - block.slide_body, playing);
          positioned.emplace_back(mark, column);
        }
        y += !line && block.slide_bullet_image ? std::max(marker_size.height(), height) : height;
        line = end;
        if (line < count) { heights[column] = y; ++column; y = 0; }
      }
      y += spacing.bottom();
      heights[column] = y;
    }
    for (auto [view, col] : positioned) {
      int offset = std::max(0, area.height() - heights[col]);
      if (shape.cell_alignment == Block::CellAlignment::kCenter) offset /= 2;
      if (shape.cell_alignment != Block::CellAlignment::kTop) view->SetY(view->y() + offset);
    }
  }

  void ReflowSlideColumns(size_t page, std::unique_ptr<views::ViewTracker> owner) {
    if (!owner->view() || !document_ || document_->format != "pptx" || page_ != page) return;
    auto* previous = views::AsViewClass<ParagraphField>(owner->view());
    if (!previous) return;
    auto* box = previous->parent();
    auto body = SlideBodyAt(*document_, previous->index);
    size_t first = body.data() - document_->blocks.data();
    auto* focused = ActiveField();
    const bool restore = focused && focused->HasFocus() && box->Contains(focused);
    if (restore && focused->IsIMEComposing()) return;
    const size_t index = restore ? focused->index : 0;
    const auto selection = restore ? focused->DocumentSelectionModel() : gfx::SelectionModel();
    size_t character = selection.caret_pos();
    if (restore && character > focused->fragment_start() && selection.caret_affinity() == gfx::CURSOR_BACKWARD) --character;
    for (size_t i = first; i < first + body.size(); ++i) fields_.erase({i, page});
    fragments_.erase(fragments_.lower_bound({first, page, 0}), fragments_.lower_bound({first + body.size(), page, 0}));
    box->RemoveAllChildViews();
    AddSlideColumns(box, first, body);
    if (restore) {
      auto* next = WordFieldAt(index, page, character);
      next->RequestFocus();
      next->RestoreDocumentSelection(selection);
    }
  }

  std::unique_ptr<views::View> CreateSheet(const BlockPage& page) {
    auto sheet = std::make_unique<views::View>();
    if (document_->format == "xlsx") {
      const auto& styles = document_->worksheet_styles[page.section];
      if (styles.chart_sheet) {
        sheet->SetUseDefaultFillLayout(false);
        auto size = styles.print_page.paper;
        for (const auto& drawing : styles.drawings) {
          if (!drawing.picture.chart) continue;
          if (!drawing.extent.IsEmpty()) size = drawing.extent;
          auto* chart = sheet->AddChildView(std::make_unique<WorksheetDrawingView>(
              *document_, drawing, size, *pictures_, base::RepeatingClosure()));
          chart->SetBoundsRect(gfx::Rect(size));
          break;
        }
        sheet->SetPreferredSize(size);
        return sheet;
      }
      auto grid = std::make_unique<WorksheetGrid>(*pictures_, base::BindRepeating([](EditorView* self, size_t sheet, CellAddress cell) {
          if (!std::ranges::contains(self->document_->visible_sheets, sheet)) return;
          base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, base::BindOnce(
              [](base::WeakPtr<EditorView> editor, size_t dest, CellAddress address) {
                if (!editor || !editor->document_ || editor->busy_) return;
                editor->Jump(dest);
                editor->QueueSheetAddress(dest, address, true);
              }, self->weak_.GetWeakPtr(), sheet, cell));
        }, base::Unretained(this)), *scroll_, *document_, page,
          base::BindRepeating([](EditorView* self, views::View* host, size_t i) {
            self->AddField(host, i, self->page_, false);
          }, base::Unretained(this)),
          base::BindRepeating(&EditorView::ReleaseSheetCell, base::Unretained(this)),
          base::BindRepeating(&EditorView::QueueSheetAddress, base::Unretained(this), page.section),
          base::BindRepeating(&EditorView::QueueTrackResize, base::Unretained(this)),
          base::BindRepeating([](EditorView* editor, SheetValueFilter filter) {
            if (editor->busy_ || editor->close_pending_ || !editor->FinishComposition()) return;
            DocumentEdits action;
            action.filter = std::move(filter);
            editor->ApplyPackageAction(std::move(action), IDS_CROFFICE_FILTER_FAILED);
          }, base::Unretained(this)));
      grid_ = grid.get();
      return grid;
    }
    if (document_->format == "pptx") {
      pictures_->ClearPrefetch();
      sheet->SetMirrored(false);
      sheet->SetUseDefaultFillLayout(false);
      sheet->SetPreferredSize(gfx::Size(document_->paper_width + 48, document_->paper_height + 32));
      auto* slide = sheet->AddChildView(CreateSlide(*document_, page, false));
      slide->SetBounds(24, 16, document_->paper_width, document_->paper_height);
    }
    return sheet;
  }

  std::unique_ptr<views::View> CreateThumbnail(size_t index) {
    if (!document_ || document_->format != "pptx" || index >= pages_.size() ||
        (document_->opening_viewport && document_->opening_viewport->section != index))
      return nullptr;
    return CreateSlide(*document_, pages_[index], true);
  }

  std::unique_ptr<views::View> CreateSlide(const OfficeDocument& source, const BlockPage& page, bool thumbnail, bool playing = false) {
    auto slide = std::make_unique<views::View>();
    std::map<int, SlideFrame> preview_frames;
    auto& frames = thumbnail ? preview_frames : slide_frames_;
    std::map<int, views::View*> shapes;
    base::span<const SlidePicture> pictures;
    if (auto it = source.slide_pictures.find(page.section); it != source.slide_pictures.end())
      pictures = it->second;
    base::span<const SlideGeometry> geometry;
    if (auto it = source.slide_geometry.find(page.section); it != source.slide_geometry.end())
      geometry = it->second;
    base::span<const SlideAction> actions;
    if (auto it = source.slide_actions.find(page.section); (!thumbnail || playing) && it != source.slide_actions.end())
      actions = it->second;
    views::View* unpositioned = nullptr;
    slide->SetMirrored(false);
    if (page.section < source.slide_backgrounds.size()) {
      const auto& background = source.slide_backgrounds.at(page.section);
      slide->SetBackground(std::make_unique<SlidePageBackground>(background));
      if (background.image.picture) {
        auto* image = slide->AddChildView(std::make_unique<OfficePictureView>(*background.image.picture, *pictures_, std::string(), background.image.tile));
        image->GetViewAccessibility().SetIsIgnored(true);
        image->SetBoundsRect(gfx::Rect(background.image.picture_origin, background.image.picture->size));
      }
    }
    slide->SetUseDefaultFillLayout(false);
    slide->SetPreferredSize(gfx::Size(source.paper_width, source.paper_height));
    auto add_paragraph = [&](views::View* host, size_t index) -> views::View* {
      const auto& block = source.blocks[index];
      if (thumbnail || (block.slide_fixed && block.link_targets.empty()))
        return host->AddChildView(std::make_unique<SlideParagraphView>(block, base::RepeatingClosure(), PlaybackLink(playing)));
      if (!block.link_targets.empty())
        return AddField(host, index, page_, false);
      if (page.end - page.first > 64) {
        auto* view = host->AddChildView(std::make_unique<SlideParagraphView>(source.blocks[index],
            base::BindRepeating(&EditorView::ActivateSlideField, weak_.GetWeakPtr(), index)));
        slide_hosts_[index] = view;
        return view;
      }
      return AddField(host, index, page_, false);
    };
    auto action_button = [&](const SlideAction& action) {
      return std::make_unique<SlideActionButton>(action,
          base::BindRepeating(&EditorView::FollowSlideLink, weak_.GetWeakPtr(), playing, action.target));
    };
    // Merge object actions with artwork in slide stacking order. Text-bearing shapes
    // use their text container as the button so individual run links remain reachable.
    auto add_artwork = [&](int shape) -> const SlideAction* {
      while (!geometry.empty() || !pictures.empty() || !actions.empty()) {
        if (!actions.empty() && (geometry.empty() || actions.front().shape < geometry.front().shape) &&
            (pictures.empty() || actions.front().shape < pictures.front().shape)) {
          const auto& action = actions.front();
          if (action.shape > shape) break;
          actions = actions.subspan(1u);
          if (action.shape == shape) return &action;
          auto* view = slide->AddChildView(action_button(action));
          frames[action.shape].action = view;
          MaskEntrance(view, page.section, action.shape, OfficeDocument::kShapeBackground, playing);
          view->SetBoundsRect(gfx::Rect(action.size));
          view->SetTransform(source.slide_transforms.at(action.shape));
          continue;
        }
        if (!geometry.empty() && (pictures.empty() || geometry.front().shape < pictures.front().shape)) {
          const auto& item = geometry.front();
          if (item.shape > shape) break;
          geometry = geometry.subspan(1u);
          if (thumbnail && item.group_frame) continue;
          const auto fill = source.shape_fills.find(item.shape);
          base::RepeatingClosure select;
          if (!thumbnail && (fill != source.shape_fills.end() || item.group_frame))
            select = base::BindRepeating(&EditorView::SelectSlideShape, weak_.GetWeakPtr(), item.shape);
          auto* view = slide->AddChildView(std::make_unique<SlideGeometryView>(item, *pictures_, std::move(select)));
          if (!thumbnail && source.shape_offsets.contains(item.shape)) {
            view->SetMoveCallback(base::BindRepeating(&EditorView::DragSlideShape, weak_.GetWeakPtr(), item.shape));
          }
          if (fill != source.shape_fills.end()) view->ShowFill(fill->second, false);
          view->SetPaintToLayer();
          view->layer()->SetFillsBoundsOpaquely(false);
          frames[item.shape].artwork = view;
          const int pad = view->Padding();
          view->SetBounds(0, 0, item.size.width() + 2 * pad, item.size.height() + 2 * pad);
          auto transform = source.slide_transforms.at(item.shape);
          transform.Translate(-pad, -pad);
          view->SetTransform(transform);
          if (auto connector = source.slide_connections.find(item.shape); connector != source.slide_connections.end())
            view->PositionConnector(source, connector->second);
          MaskEntrance(view, page.section, item.shape, OfficeDocument::kShapeBackground, playing);
          continue;
        }
        if (pictures.front().shape > shape) break;
        const auto& picture = pictures.front();
        pictures = pictures.subspan(1u);
        auto* view = slide->AddChildView(std::make_unique<OfficePictureView>(picture.image, *pictures_, picture.svg_part));
        auto& frame = frames[picture.shape];
        frame.picture = view;
        if (!picture.svg_part.empty()) {
          const auto& matrix = source.slide_transforms.at(picture.shape);
          frame.picture_scale = std::max(std::hypot(matrix.rc(0, 0), matrix.rc(1, 0)),
                                         std::hypot(matrix.rc(0, 1), matrix.rc(1, 1)));
          double scale = view_scale_;
          if (playing)
            scale = std::max(1., double(playback_window_->GetWindowBoundsInScreen().width()) / source.paper_width);
          else if (thumbnail)
            scale = SlideThumbnailScale({source.paper_width, source.paper_height}, kMaxSlidePaneWidth);
          view->SetVectorScale(frame.picture_scale * scale);
        }
        view->SetPaintToLayer();
        view->layer()->SetFillsBoundsOpaquely(false);
        view->SetBoundsRect(gfx::Rect(picture.image.size));
        view->SetTransform(source.slide_transforms.at(picture.shape));
        MaskEntrance(view, page.section, picture.shape, OfficeDocument::kShapeBackground, playing);
      }
      return nullptr;
    };
    for (size_t i = page.first; i < page.end; ++i) {
      const auto& block = source.blocks[i];
      views::View* host = slide.get();
      if (block.shape >= 0) {
        if (!shapes.contains(block.shape)) {
          auto* action = add_artwork(block.shape);
          views::View* box;
          if (action) box = slide->AddChildView(action_button(*action));
          else if (!thumbnail && source.shape_offsets.contains(block.shape)) {
            box = slide->AddChildView(std::make_unique<MovableShapeText>());
            frames[block.shape].text = box;
          } else box = slide->AddChildView(std::make_unique<views::View>());
          frames[block.shape].text = box;
          MaskEntrance(box, page.section, block.shape, OfficeDocument::kWholeShape, playing);
          if (block.slide_table_cell) {
            const auto& style = source.slide_cells.at(block.shape);
            if (style.fill) box->SetBackground(views::CreateSolidBackground(*style.fill));
            box->SetBorder(std::make_unique<SlideCellBorder>(style));
          }
          const bool horizontal = block.slide_direction == Block::TextDirection::kHorizontal;
          const bool vertical = !horizontal && block.slide_direction != Block::TextDirection::kOther;
          const bool columns = horizontal && block.slide_columns > 1 && !block.fit_shape_to_text && !block.slide_table_cell;
          if (columns || vertical || block.slide_anchor_center) {
            box->SetMirrored(false);
            box->SetUseDefaultFillLayout(false);
            box->SetPaintToLayer();
            box->layer()->SetMasksToBounds(true);
            box->layer()->SetFillsBoundsOpaquely(false);
            box->SetBoundsRect(block.bounds);
            box->SetTransform(SlideTextTransform(source, block, box->size()));
            auto area = box->GetLocalBounds();
            area.Inset(block.slide_insets);
            auto* flow = box->AddChildView(std::make_unique<views::View>());
            flow->SetMirrored(false);
            flow->SetUseDefaultFillLayout(false);
            if (vertical) {
              const bool clockwise = block.slide_direction != Block::TextDirection::kCounterclockwise;
              flow->SetBounds(area.x(), area.y(), area.height(), area.width());
              gfx::Transform rotation;
              rotation.Translate(clockwise ? area.width() : 0, clockwise ? 0 : area.height());
              rotation.Rotate(clockwise ? 90 : -90);
              flow->SetPaintToLayer();
              flow->layer()->SetFillsBoundsOpaquely(false);
              flow->SetTransform(rotation);
            } else flow->SetBoundsRect(area);
            if (block.fit_shape_to_text) {
              frames[block.shape].text = box;
              frames[block.shape].centered_flow = flow;
              SizeSlideFrame(source, i, frames[block.shape]);
            }
            auto body = SlideBodyAt(source, i);
            AddSlideColumns(flow, i, body, thumbnail, playing);
            i += body.size() - 1;
            continue;
          }
          auto* layout = box->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kVertical,
              block.slide_insets));
          if (block.cell_alignment == Block::CellAlignment::kCenter)
            layout->set_main_axis_alignment(views::BoxLayout::MainAxisAlignment::kCenter);
          if (block.cell_alignment == Block::CellAlignment::kBottom)
            layout->set_main_axis_alignment(views::BoxLayout::MainAxisAlignment::kEnd);
          box->SetPaintToLayer();
          box->layer()->SetFillsBoundsOpaquely(false);
          box->SetBoundsRect(block.bounds);
          if (block.fit_shape_to_text) {
            frames[block.shape].text = box;
            SizeSlideFrame(source, i, frames[block.shape]);
          }
          box->SetTransform(SlideTextTransform(source, block, box->size()));
          shapes[block.shape] = box;
        }
        host = shapes.at(block.shape);
      } else {
        if (!unpositioned) {
          unpositioned = slide->AddChildView(std::make_unique<views::View>());
          unpositioned->SetBoundsRect(gfx::Rect(source.paper_width, source.paper_height));
          unpositioned->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kVertical));
        }
        host = unpositioned;
      }
      if (!block.caption.empty())
        host->AddChildView(std::make_unique<views::Label>(block.caption));
      if (block.slide_before.value || block.slide_after.value) {
        const bool first = i == page.first || source.blocks[i - 1].slide_body != block.slide_body;
        const bool last = i + 1 == page.end || source.blocks[i + 1].slide_body != block.slide_body;
        const int width = block.shape >= 0 ? block.bounds.width() - block.slide_insets.width() :
                                             source.paper_width - 12;
        const auto spacing = SlideParagraphSpacing(block, width - block.left_indent - block.right_indent, first, last);
        if (!spacing.IsEmpty()) {
          host = host->AddChildView(std::make_unique<views::View>());
          host->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kVertical, spacing));
        }
      }
      if (HasSlideMarker(block) || block.left_indent || block.right_indent) {
        auto* line = host->AddChildView(std::make_unique<views::View>());
        const bool rtl = block.slide_rtl.value_or(false);
        line->SetMirrored(rtl);
        const int leading = rtl ? block.right_indent : block.left_indent;
        const int trailing = rtl ? block.left_indent : block.right_indent;
        const int start = !HasSlideMarker(block) ? leading : std::max(0, leading + block.first_indent);
        auto* layout = line->SetLayoutManager(std::make_unique<views::BoxLayout>(
            Orientation::kHorizontal, gfx::Insets::TLBR(0, start, 0, trailing)));
        if (block.slide_bullet_image) {
          auto* mark = AddPictureMarker(line, block, leading - start);
          if (!thumbnail) slide_markers_[i] = mark;
        }
        else if (!block.list_marker.text.empty()) {
          auto* mark = line->AddChildView(std::make_unique<views::Label>(block.list_marker.text));
          UpdateSlideMarker(mark, block);
          if (!thumbnail) slide_markers_[i] = mark;
        }
        MaskEntrance(line, page.section, block.shape, i - block.slide_body, playing);
        auto* field = add_paragraph(line, i);
        layout->SetFlexForView(field, 1);
      } else MaskEntrance(add_paragraph(host, i), page.section, block.shape, i - block.slide_body, playing);
    }
    add_artwork(std::numeric_limits<int>::max());
    for (const auto& [id, frame] : frames) {
      auto connection = source.slide_connections.find(id);
      if (frame.artwork && connection != source.slide_connections.end() &&
          (source.fitted_slide_sizes.contains(connection->second.start_shape) || source.fitted_slide_sizes.contains(connection->second.end_shape)))
        frame.artwork->PositionConnector(source, connection->second);
    }
    if (thumbnail) return slide;
    for (auto& [shape, frame] : frames) frame.display_offset = source.SlideOffset(shape, source.shape_offsets);
    if (!source.slide_view.visible_guides.empty()) {
      auto* guides = slide->AddChildView(std::make_unique<views::View>());
      guides->SetCanProcessEventsWithinSubtree(false);
      guides->GetViewAccessibility().SetIsIgnored(true);
      guides->SetPaintToLayer();
      guides->layer()->SetFillsBoundsOpaquely(false);
      guides->SetBackground(std::make_unique<SlideGuideBackground>(source.slide_view));
      guides->SetBounds(0, 0, source.paper_width, source.paper_height);
    }
    auto prefetch_slide = [&](size_t index) {
      const auto& adjacent = pages_[index];
      auto it = document_->slide_pictures.find(adjacent.section);
      if (it != document_->slide_pictures.end()) {
        for (const auto& image : it->second) {
          pictures_->Request(image.svg_part, image.image.size, true);
          pictures_->Request(image.image.part, image.image.size, false);
        }
      }
      for (size_t i = adjacent.first; i < adjacent.end; ++i) {
        const auto& bullet = document_->blocks[i].slide_bullet_image;
        if (bullet) pictures_->Request(bullet->part, bullet->size, false);
      }
    };
    if (page_ + 1 < pages_.size()) prefetch_slide(page_ + 1);
    if (page_ > 0) prefetch_slide(page_ - 1);
    return slide;
  }

  WordPageNumber FieldNumber(size_t block, size_t offset) const {
    auto number = pages_[PageForBlock(block, offset)].number;
    number.section_number = document_->blocks[block].section + 1;
    number.section_pages = section_page_counts_[document_->blocks[block].section];
    return number;
  }

  size_t FieldPageCount() const {
    const auto& first = document_->word_sections.front();
    return pages_.size() - (first.title_page && first.start == 0 && !pages_.empty() ? 1 : 0);
  }

  std::optional<size_t> PageCount() const {
    return opening_layout_ || pages_.empty() ? std::nullopt : std::optional(FieldPageCount());
  }

  int DisplayLength(int length) const {
    return base::ClampRound(length * view_scale_);
  }

  size_t PageAt(int y) const {
    auto next = std::ranges::upper_bound(pages_, y, {}, [this](const BlockPage& page) {
      return DisplayLength(page.top);
    });
    return next == pages_.begin() ? 0 : next - pages_.begin() - 1;
  }

  size_t PageForBlock(size_t block, size_t character = 0) const {
    if (document_->format == "docx") {
      if (block >= locations_.size() || locations_[block].empty()) return pages_.size() - 1;
      const auto& parts = locations_[block];
      auto next = std::ranges::upper_bound(parts, character, {}, &std::pair<size_t, size_t>::first);
      return next == parts.begin() ? parts.front().second : std::prev(next)->second;
    }
    auto next = std::ranges::upper_bound(pages_, block, {}, &BlockPage::first);
    return next == pages_.begin() ? 0 : next - pages_.begin() - 1;
  }

  void FollowTextLink(const std::string& name) { FollowSlideLink(false, name); }
  void FollowSlideLink(bool playing, const std::string& name) {
    if (name.starts_with(kExternalLink)) { FollowBookmark(name); return; }
    if (document_ && document_->format == "pptx") {
      constexpr std::string_view prefix = "ppaction://hlinkshowjump?jump=";
      const size_t current = playing ? playback_page_ : page_;
      auto navigate = [&](size_t section) {
        if (!playing) { Jump(section); return; }
        auto it = std::ranges::find(pages_, section, &BlockPage::section);
        if (it == pages_.end()) return;
        const size_t target = it - pages_.begin();
        auto position = std::ranges::find(playback_order_, target);
        if (position != playback_order_.end()) playback_index_ = position - playback_order_.begin();
        playback_previous_ = current;
        playback_page_ = it - pages_.begin();
        playback_step_ = 0;
        ShowPlayback();
      };
      if (name.starts_with(prefix) && current < pages_.size()) {
        auto target = std::string_view(name).substr(prefix.size());
        size_t next = current;
        if (target == "lastslideviewed") {
          next = (playing ? playback_previous_ : previous_slide_).value_or(current);
        } else if (playing) {
          size_t index = playback_index_;
          if (target == "firstslide") index = 0;
          else if (target == "lastslide") index = playback_order_.size() - 1;
          else if (target == "nextslide" && index + 1 < playback_order_.size()) ++index;
          else if (target == "previousslide" && index) --index;
          else return;
          playback_previous_ = current;
          playback_index_ = index;
          playback_page_ = playback_order_[index];
          playback_step_ = 0;
          ShowPlayback();
          return;
        } else {
          const bool forward = target == "firstslide" || target == "nextslide";
          if (target == "firstslide") next = 0;
          else if (target == "lastslide") next = pages_.size() - 1;
          else if (target == "previousslide" && next) --next;
          else if (target == "nextslide" && next + 1 < pages_.size()) ++next;
          else return;
          while (document_->hidden_slides.contains(pages_[next].section)) {
            if (forward && next + 1 < pages_.size()) ++next;
            else if (!forward && next) --next;
            else return;
          }
        }
        if (next != current && next < pages_.size()) navigate(pages_[next].section);
        return;
      }
      auto slide = document_->slide_by_part.find(name);
      if (slide != document_->slide_by_part.end()) navigate(slide->second);
      return;
    }
    FollowBookmark(name);
  }

  void FollowBookmark(const std::string& name) {
    if (!document_ || document_->blocks.empty() || busy_ || close_pending_) return;
    if (name.starts_with(kExternalLink)) {
      OpenOfficeLink(name.substr(1));
      return;
    }
    auto found = document_->bookmarks.find(name);
    if (found == document_->bookmarks.end() && !name.empty()) return;
    const Bookmark mark = found == document_->bookmarks.end() ? Bookmark{0, 0} : found->second;
    FinishComposition();
    if (opening_layout_) Reflow();
    typing_.cursor.reset();
    const size_t block = std::min(document_->BookmarkBlock(mark), document_->blocks.size() - 1);
    const size_t page = PageForBlock(block, BookmarkOffset({block, mark.first_run}));
    EnsureWordPage(page);
    auto* sheet = live_pages_.at(page).get();
    sheet->DeprecatedLayoutImmediately();
    views::View* target;
    gfx::Rect local;
    if (auto* field = WordFieldAt(block, page, BookmarkOffset({block, mark.first_run}))) {
      target = field;
      const size_t first_run = mark.block == document_->blocks[block].source_index ? mark.first_run : document_->blocks[block].original.size();
      local = field->MoveToBookmark(first_run);
      active_ = block;
      active_page_ = page;
    } else {
      target = sheet->GetViewByID(static_cast<int>(block + 1));
      if (!target) return;
      local = target->GetLocalBounds();
    }
    target->ScrollRectToVisible(local);
    auto* canvas = scroll_->contents();
    const gfx::Rect rect = views::View::ConvertRectToTarget(target, canvas, local);
    const gfx::Rect viewport = scroll_->GetVisibleRect();
    const int y = std::clamp(rect.y() - kPageGap, 0, std::max(0, canvas->height() - viewport.height()));
    scroll_->ScrollToOffset(gfx::PointF(viewport.x(), y));
    UpdateControls();
  }

  void SetWordCanvasSize() {
    const auto& last = pages_.back();
    int height = base::ClampAdd(last.top, last.display_height, document_->hide_word_page_space ? 1 : kPageGap);
    scroll_->contents()->SetPreferredSize(gfx::Size(DisplayLength(document_->paper_width),
                                                    DisplayLength(height)));
  }

  using Sheets = std::map<size_t, raw_ptr<WordPageView>>;

  Sheets::iterator RemoveWordPage(Sheets::iterator it, const BlockPage& page) {
    for (const auto& piece : page.pieces) {
      fragments_.erase({piece.block, it->first, piece.text_start});
      fields_.erase({piece.block, it->first});
    }
    if (active_ && active_page_ == it->first) active_.reset();
    auto* sheet = it->second.get();
    auto next = live_pages_.erase(it);
    scroll_->contents()->RemoveChildViewT(sheet->parent() == scroll_->contents() ? sheet : sheet->parent());
    return next;
  }

  void EnsureWordPage(size_t index) {
    auto* canvas = scroll_->contents();
    auto it = live_pages_.lower_bound(index);
    if (it == live_pages_.end() || it->first != index) {
      auto page_view = CreateWordSheet(index);
      auto* sheet = page_view.get();
      const auto slot = std::distance(live_pages_.begin(), it);
      if (document_->hide_word_page_space) {
        auto* clip = canvas->AddChildViewAt(std::make_unique<views::View>(), slot);
        clip->SetUseDefaultFillLayout(false);
        clip->SetPaintToLayer();
        clip->layer()->SetMasksToBounds(true);
        clip->layer()->SetFillsBoundsOpaquely(false);
        clip->AddChildView(std::move(page_view));
      } else canvas->AddChildViewAt(std::move(page_view), slot);
      it = live_pages_.emplace_hint(it, index, sheet);
    }
    const auto& page = pages_[index];
    const int paper_width = document_->word_sections[page.section].paper_width;
    const int left = (canvas->width() - DisplayLength(paper_width)) / 2;
    views::View* surface = it->second;
    int height = page.height;
    if (document_->hide_word_page_space) {
      surface->SetBounds(0, -page.display_inset, paper_width, height);
      surface = surface->parent();
      height = page.display_height;
    }
    surface->SetBounds(canvas->GetMirroredXWithWidthInView(left, paper_width),
                       DisplayLength(page.top), paper_width, height);
    const auto transform = gfx::Transform::MakeScale(view_scale_);
    if (surface->GetTransform() != transform) surface->SetTransform(transform);
  }

  void OnContentsScrolled() {
    if (!grid_) {
      ScheduleWordViewport();
      return;
    }
    // The clips live inside the scrolling layer. Move them and populate exposed
    // cells before the compositor can present the new offset with the old clips.
    if (scaled_sheet_ && scroll_->contents() == scaled_sheet_ && grid_->IsDrawn()) {
      grid_->UpdateViewport(SheetViewport());
      PrioritizeVisibleRows();
    }
  }

  void RequestViewport(size_t section, int row) {
    if (!document_ || !document_->opening_viewport || installing_viewport_ || close_pending_) return;
    OpeningViewport request;
    request.section = section;
    request.row = row;
    request.height = std::max(1, SheetViewport().height());
    wanted_viewport_ = request;
    if (viewport_in_flight_) return;
    viewport_in_flight_ = true;
    base::ThreadPool::PostTaskAndReplyWithResult(FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
        base::BindOnce(&OfficeDocument::Preview, document_->snapshot, request),
        base::BindOnce(&EditorView::ViewportReady, weak_.GetWeakPtr(), opening_generation_, request));
  }

  void ViewportReady(uint64_t epoch, OpeningViewport request, std::unique_ptr<OfficeDocument> next) {
    if (epoch != opening_generation_) return;
    viewport_in_flight_ = false;
    if (!document_ || !document_->opening_viewport || !wanted_viewport_ || close_pending_) return;
    const auto wanted = *wanted_viewport_;
    if (request.section != wanted.section || (request.row != wanted.row &&
        (!next || wanted.row < next->opening_viewport->first_row || wanted.row > next->opening_viewport->last_row))) {
      RequestViewport(*wanted.section, wanted.row);
      return;
    }
    if (next) {
      next->path = path_;
      Loaded(std::move(next));
    }
  }

  void PrioritizeVisibleRows() {
    if (installing_viewport_ || !grid_ || !document_->opening_viewport) return;
    const auto& projection = *document_->opening_viewport;
    if (wanted_viewport_ && wanted_viewport_->section != projection.section) return;
    const auto viewport = SheetViewport();
    if (viewport.IsEmpty()) return;
    const auto& sheet = document_->worksheet_styles[*projection.section];
    const auto& rows = sheet.row_geometry;
    const int frozen = rows.Offset(sheet.frozen_rows + 1);
    if (std::min(frozen, viewport.height()) > projection.height) {
      RequestViewport(*projection.section, std::min(SheetRowGeometry::kLastRow,
          rows.RowAtOffset(viewport.y() + frozen)));
      return;
    }
    if (frozen >= viewport.height()) return;
    const int first = std::min(SheetRowGeometry::kLastRow, rows.RowAtOffset(viewport.y() + frozen));
    const int last = std::min(SheetRowGeometry::kLastRow, rows.RowAtOffset(viewport.bottom() - 1));
    if (first < projection.first_row || last > projection.last_row) RequestViewport(*projection.section, first);
    else wanted_viewport_.reset();
  }

  void ScheduleWordViewport() {
    if (!document_ || (!grid_ && document_->format != "docx") || viewport_pending_) return;
    viewport_pending_ = true;
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&EditorView::SyncWordViewport, weak_.GetWeakPtr()));
  }

  void SyncWordViewport() {
    viewport_pending_ = false;
    if (grid_ && scroll_->contents() && GetWidget() && IsDrawn()) {
      if (SheetViewport().IsEmpty()) return;
      if (auto origin = grid_->TakeOpeningOffset()) ScrollSheet(*origin);
      grid_->UpdateViewport(SheetViewport());
      PrioritizeVisibleRows();
      return;
    }
    if (!GetVisible() || !GetWidget()) return;
    if (!document_ || document_->format != "docx" || pages_.empty() || !scroll_->contents()) return;
    gfx::Rect visible = scroll_->GetVisibleRect();
    if (visible.IsEmpty()) return;
    const int paper_width = std::max(1, visible.width() - 2 * kPageGap);
    double scale = manual_scale_;
    const auto& section = document_->word_sections[pages_.front().section];
    const bool text_fit = fit_width_ && use_opening_zoom_ && document_->word_zoom_mode == "textFit";
    if (fit_width_) {
      const int width = text_fit ? section.paper_width - section.margin_left - section.margin_right : document_->paper_width;
      scale = double(paper_width) / std::max(1, width);
      if (use_opening_zoom_ && document_->word_zoom_mode == "fullPage")
        scale = std::min(scale, double(std::max(1, visible.height() - 2 * kPageGap)) / section.paper_height);
    }
    if (scale != view_scale_ || (text_fit && align_opening_text_)) {
      align_opening_text_ = false;
      auto* canvas = scroll_->contents();
      auto* field = ActiveField();
      std::optional<gfx::Vector2d> caret_offset;
      if (field) {
        const auto caret = field->CaretInCanvas(canvas);
        if (visible.Intersects(caret)) caret_offset = caret.origin() - visible.origin();
      }
      auto offset = scroll_->CurrentOffset();
      offset.Scale(scale / view_scale_);
      view_scale_ = scale;
      UpdateZoom();
      SetWordCanvasSize();
      scroll_->DeprecatedLayoutImmediately();
      if (caret_offset && field == ActiveField()) {
        EnsureWordPage(active_page_);
        offset = gfx::PointF(field->CaretInCanvas(canvas).origin() - *caret_offset);
      }
      const auto viewport = scroll_->GetVisibleRect();
      if (text_fit && !caret_offset) {
        const int left = (canvas->width() - DisplayLength(section.paper_width)) / 2;
        offset.set_x(left + DisplayLength(section.margin_left) - kPageGap);
      }
      offset.SetToMax(gfx::PointF());
      offset.SetToMin(gfx::PointF(std::max(0, canvas->width() - viewport.width()),
                                  std::max(0, canvas->height() - viewport.height())));
      scroll_->ScrollToOffset(offset);
      visible = scroll_->GetVisibleRect();
    }
    const size_t first = PageAt(visible.y());
    const size_t begin = first > 0 ? first - 1 : 0;
    const size_t end = std::min(pages_.size(), PageAt(visible.bottom()) + 2);
    auto* focus = GetWidget()->GetFocusManager();
    const auto* focus_to_keep = focus->GetFocusedView();
    if (!focus_to_keep) focus_to_keep = focus->GetStoredFocusView();
    for (auto it = live_pages_.begin(); it != live_pages_.end();) {
      if (it->first >= begin && it->first < end) { ++it; continue; }
      // A scroll must not destroy an active input method composition or selection.
      if (it->second->Contains(focus_to_keep)) {
        EnsureWordPage(it->first);
        ++it;
        continue;
      }
      bool lose_active = active_ && active_page_ == it->first;
      it = RemoveWordPage(it, pages_[it->first]);
      if (lose_active) UpdateControls();
    }
    const size_t last = PageAt(visible.bottom());
    for (size_t i = first; i <= last; ++i) EnsureWordPage(i);
    if (begin < first) EnsureWordPage(begin);
    if (last + 1 < end) EnsureWordPage(last + 1);
    if (page_ != first) {
      page_ = first;
      UpdatePosition();
    }
  }

  void UpdateSheetScrollBar() {
    auto* bar = scroll_->horizontal_scroll_bar();
    gfx::Transform transform;
    if (grid_ && grid_->SheetRTL() != bar->GetMirrored()) {
      transform.Translate(bar->width(), 0);
      transform.Scale(-1, 1);
    }
    if (bar->GetTransform() != transform) bar->SetTransform(transform);
  }

  void DrawPage() {
    if (document_->format == "pptx" && page_ < pages_.size() && shown_slide_ != page_) {
      previous_slide_ = shown_slide_;
      shown_slide_ = page_;
    }
    grid_ = nullptr;
    UpdateSheetScrollBar();
    active_.reset();
    slide_markers_.clear();
    selected_shape_.reset();
    slide_frames_.clear();
    slide_hosts_.clear();
    fragments_.clear();
    fields_.clear();
    live_pages_.clear();
    if (document_->format == "docx") {
      auto canvas = std::make_unique<views::View>();
      canvas->SetUseDefaultFillLayout(false);
      scroll_->SetContents(std::move(canvas));
      SetWordCanvasSize();
      SyncWordViewport();
    } else {
      auto sheet = std::make_unique<ScaledSheet>(
          pages_.empty() ? std::make_unique<views::View>() : CreateSheet(pages_[page_]),
          document_->format == "pptx" && !document_->slide_view.fit ? document_->slide_view.origin : std::nullopt);
      scaled_sheet_ = nullptr;
      scaled_sheet_ = scroll_->SetContents(std::move(sheet));
      if (fit_slide_ && !pages_.empty())
        scaled_sheet_->FitToViewport(base::BindRepeating(&EditorView::OnSlideFitScale, weak_.GetWeakPtr()));
      else
        scaled_sheet_->SetScale(view_scale_);
      if (grid_) {
        scroll_->DeprecatedLayoutImmediately();
        SyncWordViewport();
        ScheduleWordViewport();
      }
    }
    UpdatePosition();
    UpdateControls();
  }

  size_t RequestedPage() const {
    if (!wanted_viewport_ || !wanted_viewport_->section) return page_;
    auto it = std::ranges::lower_bound(pages_, *wanted_viewport_->section, {}, &BlockPage::section);
    return it == pages_.end() ? page_ : static_cast<size_t>(it - pages_.begin());
  }

  void Previous() {
    const size_t page = RequestedPage();
    if (page > 0) Jump(pages_[page - 1].section);
  }

  void Next() {
    const size_t page = RequestedPage();
    if (page + 1 < pages_.size()) Jump(pages_[page + 1].section);
  }

  void OnBeforePaste(views::Textfield* sender,
                     base::OnceCallback<void(std::optional<std::u16string>)> callback) override {
    if (!document_ || document_->format != "docx") {
      std::move(callback).Run(std::nullopt);
      return;
    }
    ui::Clipboard::GetForCurrentThread()->ReadText(ui::ClipboardBuffer::kCopyPaste, std::nullopt,
        base::BindPostTaskToCurrentDefault(base::BindOnce(&EditorView::PasteWord, weak_.GetWeakPtr(),
            std::make_unique<views::ViewTracker>(sender), std::move(callback))));
  }

  void PasteWord(std::unique_ptr<views::ViewTracker> target,
                 base::OnceCallback<void(std::optional<std::u16string>)> callback, std::u16string text) {
    if (!target->view() || !target->view()->HasFocus() || (busy_ && !saving_) || close_pending_) {
      std::move(callback).Run(std::u16string());
      return;
    }
    if (text.find_first_of(u"\r\n") == text.npos) {
      std::move(callback).Run(std::move(text));
      return;
    }
    base::ReplaceSubstringsAfterOffset(&text, 0, u"\r\n", u"\n");
    std::ranges::replace(text, u'\r', u'\n');
    // Finish the Textfield clipboard callback before removing its page.
    std::move(callback).Run(std::u16string());
    FinishComposition();
    auto* field = static_cast<ParagraphField*>(target->view());
    if (!field || field->GetReadOnly()) return;
    Cursor cursor{field->index, field->DocumentSelection()};
    const std::optional<CharacterFormat> style = typing_.At(cursor.block, cursor.selection)
        ? std::optional(typing_.format) : std::nullopt;
    DetachParagraphViews();
    ShowParagraphChange(document_->Split(cursor, text, style ? &*style : nullptr));
  }

  bool HandleMouseEvent(views::Textfield* sender, const ui::MouseEvent& event) override {
    if (grid_ && !updating_ && event.type() == ui::EventType::kMousePressed && event.IsOnlyLeftMouseButton()) {
      const auto& cell = document_->blocks[static_cast<ParagraphField*>(sender)->index];
      if (!document_->worksheet_styles[cell.section].selected_ranges.empty()) {
        grid_->SelectCell({cell.row, cell.column}, true);
        UpdateControls();
      }
    }
    return false;
  }

  void OnBeforeUserAction(views::Textfield* sender) override {
    if (updating_) return;
    auto* field = static_cast<ParagraphField*>(sender);
    active_ = field->index;
    if (field->fragment()) {
      auto it = fragments_.lower_bound({field->index, 0, 0});
      while (it != fragments_.end() && std::get<0>(it->first) == field->index) {
        if (it->second == field) { fields_[{field->index, std::get<1>(it->first)}] = field; break; }
        ++it;
      }
    }
    for (auto it = fields_.lower_bound({field->index, 0});
         it != fields_.end() && it->first.first == field->index; ++it)
      if (it->second == field) active_page_ = it->first.second;
    if (!field->IsIMEComposing()) {
      field->before = field->DocumentSelection();
      if (!typing_.At(field->index, field->before)) typing_.cursor.reset();
    }
  }

  void RefreshFormulaDisplays() {
    for (const auto& [position, field] : fields_) {
      const auto& block = document_->blocks[position.first];
      if (block.sheet_value == SheetValue::kFormula || document_->EnteredFormula(block) ||
          !document_->worksheet_styles[block.section].conditions.empty())
        field->RefreshDisplay();
    }
    if (grid_) grid_->RefreshPaintedCells();
  }

  struct SlideFrame {
    raw_ptr<views::View> text = nullptr;
    raw_ptr<views::View> centered_flow = nullptr;
    raw_ptr<views::View> action = nullptr;
    raw_ptr<SlideGeometryView> artwork = nullptr;
    raw_ptr<OfficePictureView> picture = nullptr;
    gfx::Vector2d display_offset;
    double picture_scale = 1;
  };
  void ResizeSlideFrame(size_t index) {
    const auto& block = document_->blocks[index];
    if (!block.fit_shape_to_text) return;
    auto it = slide_frames_.find(block.shape);
    if (it != slide_frames_.end() && it->second.text) {
      SizeSlideFrame(*document_, index, it->second);
      for (const auto& [id, connection] : document_->slide_connections) {
        if (connection.start_shape != block.shape && connection.end_shape != block.shape) continue;
        auto line = slide_frames_.find(id);
        if (line != slide_frames_.end() && line->second.artwork)
          line->second.artwork->PositionConnector(*document_, connection);
      }
    }
  }

  void SizeSlideFrame(const OfficeDocument& source, size_t index, SlideFrame& frame) {
    const auto& block = source.blocks[index];
    const auto size = FittedSlideSize(SlideBodyAt(source, index));
    if (&source == document_.get()) {
      if (size == block.bounds.size()) document_->fitted_slide_sizes.erase(block.shape);
      else document_->fitted_slide_sizes[block.shape] = size;
    }
    frame.text->SetSize(size);
    if (auto* flow = frame.centered_flow.get()) {
      gfx::Rect area(size);
      area.Inset(block.slide_insets);
      flow->SetBoundsRect(area);
    }
    frame.text->SetTransform(SlideTextTransform(source, block, size));
    if (auto* art = frame.artwork.get()) {
      const int pad = 2 * art->Padding();
      art->SetSize({size.width() + pad, size.height() + pad});
      auto transform = source.slide_transforms.at(block.shape);
      auto shift = source.SlideResizeShift(block, size);
      transform.PostTranslate(shift.x(), shift.y());
      transform.Translate(-art->Padding(), -art->Padding());
      art->SetTransform(transform);
    }
  }

  void RefreshFields(size_t index) {
    if (auto marker = slide_markers_.find(index); marker != slide_markers_.end()) {
      const auto& paragraph = document_->blocks[index];
      if (auto* label = views::AsViewClass<views::Label>(marker->second.get())) UpdateSlideMarker(label, paragraph);
      else {
        const int leading = paragraph.slide_rtl.value_or(false) ? paragraph.right_indent : paragraph.left_indent;
        SizePictureMarker(marker->second, paragraph, leading - std::max(0, leading + paragraph.first_indent));
      }
    }
    ResizeSlideFrame(index);
    base::AutoReset<bool> refreshing(&updating_, true);
    const auto& block = document_->blocks[index];
    for (auto it = fragments_.lower_bound({index, 0, 0}); it != fragments_.end() && std::get<0>(it->first) == index; ++it) {
      it->second->RefreshDisplay();
      it->second->ApplyFormatting(block);
    }
    for (auto it = fields_.lower_bound({index, 0}); it != fields_.end() && it->first.first == index; ++it) {
      it->second->RefreshDisplay();
      it->second->ApplyFormatting(block);
    }
  }

  void FollowCaret() {
    if (!document_ || document_->format != "docx" || !active_ || reflow_pending_) return;
    auto current = fields_.find({*active_, active_page_});
    if (current == fields_.end() || !current->second->HasFocus() || current->second->IsIMEComposing()) return;
    const auto selection = current->second->DocumentSelectionModel();
    const auto target = PageForBlock(*active_, current->second->CaretLineStart());
    if (target == active_page_) return;
    EnsureWordPage(target);
    active_page_ = target;
    auto* field = WordFieldAt(*active_, target, selection.caret_pos());
    field->RestoreDocumentSelection(selection);
    field->RequestFocus();
    scroll_->contents()->ScrollRectToVisible(field->CaretInCanvas(scroll_->contents()));
  }

  struct CellDraft {
    Cursor before;
    gfx::Range after;
    std::u16string text;
  };

  void AcceptCell() {
    if (!draft_) return;
    auto draft = std::exchange(draft_, {});
    confirm_cell_ = false;
    const auto& cell = document_->blocks[draft->before.block];
    const int column = cell.column;
    const auto& widths = document_->worksheet_styles[cell.section].auto_widths;
    const double previous = widths.contains(column) ? widths.at(column) : 0;
    document_->Edit(draft->before, draft->after, draft->text);
    if (grid_ && widths.contains(column) && widths.at(column) != previous) {
      // The commit may run inside a focus callback owned by the old grid.
      base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE, base::BindOnce(
          [](base::WeakPtr<EditorView> editor, std::unique_ptr<views::ViewTracker> source) {
            if (editor && editor->grid_ && editor->grid_ == source->view())
              editor->ApplySheetStructure([] {});
          }, weak_.GetWeakPtr(), std::make_unique<views::ViewTracker>(grid_)));
    }
    RefreshFields(draft->before.block);
    RefreshFormulaDisplays();
    Message(0);
  }
  void CancelCell() {
    if (!draft_) return;
    auto draft = std::exchange(draft_, {});
    confirm_cell_ = false;
    RefreshFields(draft->before.block);
    Message(0);
  }
  bool CommitCell() {
    if (!draft_) return true;
    if (confirm_cell_) return false;
    const auto& block = document_->blocks[draft_->before.block];
    const auto* rule = document_->worksheet_styles[block.section].Validation({block.row, block.column});
    if (!rule || document_->AcceptsCellInput(*rule, block, draft_->text)) { AcceptCell(); return true; }
    const bool stop = rule->alert == CellValidation::Alert::kStop;
    const int prompt = stop ? IDS_CROFFICE_INVALID_CELL : rule->alert == CellValidation::Alert::kWarning ?
        IDS_CROFFICE_WARN_CELL : IDS_CROFFICE_INFO_CELL;
    const auto message = rule->message.empty() ? GetStringUTF16(prompt) : rule->message;
    std::u16string prompt_text = block.caption;
    if (!draft_->text.empty())
      prompt_text += u" · “" + gfx::TruncateString(draft_->text, 40, gfx::CHARACTER_BREAK) + u"”";
    if (!rule->title.empty()) prompt_text += u" · " + rule->title;
    if (stop) CancelCell();
    else confirm_cell_ = true;
    status_->SetText(prompt_text + u" · " + message);
    UpdateControls();
    return false;
  }

  void OnAfterUserAction(views::Textfield* sender) override {
    auto* field = static_cast<ParagraphField*>(sender);
    if (!document_ || (busy_ && !saving_) || updating_)
      return;
    if (field->IsIMEComposing()) {
      field->RestoreTextStylesIfNeeded();
      return;
    }
    const Block& block = document_->blocks[field->index];
    if (document_->format == "xlsx" && field->HasFocus() && !field->GetReadOnly()) {
      if (confirm_cell_) return;
      if (!FitsExcelCell(field->GetText()) && field->GetText() != block.Text()) {
        auto [it, inserted] = length_drafts_.try_emplace(field->index, CellDraft{{field->index, field->before}, {}, {}});
        if (draft_ && draft_->before.block == field->index) {
          it->second.before = draft_->before;
          draft_.reset();
        }
        it->second.after = field->DocumentSelection();
        it->second.text = field->GetText();
        field->length_draft = true;
        Message(IDS_CROFFICE_CELL_TOO_LONG);
        return;
      }
      if (auto it = length_drafts_.find(field->index); it != length_drafts_.end()) {
        field->before = it->second.before.selection;
        field->length_draft = false;
        length_drafts_.erase(it);
        Message(0);
      }
    }
    if (document_->format == "xlsx" && field->HasFocus() && !field->GetReadOnly() &&
        (!document_->full_precision || document_->worksheet_styles[block.section].IsBestFit(block.column) ||
         block.boolean_cell || document_->MayEnterPercentage(block.cell_style) ||
         document_->worksheet_styles[block.section].Validation({block.row, block.column}))) {
      if (confirm_cell_) return;
      if (field->GetText() == block.Text()) draft_.reset();
      else {
        if (!draft_) draft_ = CellDraft{{field->index, field->before}, {}, {}};
        draft_->after = field->DocumentSelection();
        draft_->text = field->GetText();
      }
      UpdateControls();
      return;
    }
    if (!field->GetReadOnly() && (document_->format != "xlsx" || field->HasFocus()) &&
        field->DocumentText() != document_->blocks[field->index].Text()) {
      const auto* style = typing_.At(field->index, field->before);
      document_->Edit({field->index, field->before}, field->DocumentSelection(), field->DocumentText(), style);
      field->DidEditFragment();
      if (style) typing_.cursor = Cursor{field->index, field->DocumentSelection()};
      if (field->index < metrics_.size()) metrics_[field->index].width = 0;
      RefreshFields(field->index);
      if (document_->format == "xlsx") RefreshFormulaDisplays();
      if (document_->format == "docx") reflow_pending_ = true;
      if (document_->format == "pptx" && field->fragment()) {
        base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE,
            base::BindOnce(&EditorView::ReflowSlideColumns, weak_.GetWeakPtr(), page_,
                           std::make_unique<views::ViewTracker>(field)));
      }
    } else {
      if (!typing_.At(field->index, field->DocumentSelection())) typing_.cursor.reset();
      field->RestoreTextStylesIfNeeded();
    }
    if (reflow_pending_) {
      const bool lines_changed = locations_[field->index].size() > 1 ||
                                 field->GetNumLines() != metrics_[field->index].lines.size();
      if (lines_changed || !reflow_timer_.IsRunning())
        reflow_timer_.Start(FROM_HERE, lines_changed ? base::TimeDelta() : base::Milliseconds(180),
                            this, &EditorView::Reflow);
    } else if (document_->format == "docx" && field->HasFocus() &&
               locations_[field->index].size() > 1 &&
               active_page_ != PageForBlock(field->index, field->CaretLineStart())) {
      base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
          FROM_HERE, base::BindOnce(&EditorView::FollowCaret, weak_.GetWeakPtr()));
    }
    UpdateControls();
  }

  bool FinishComposition() {
    if (sheet_tools_->input()->IsIMEComposing())
      static_cast<ui::TextInputClient*>(sheet_tools_->input())->ConfirmCompositionText(false);
    for (const auto& [index, field] : fields_) {
      if (field->IsIMEComposing())
        static_cast<ui::TextInputClient*>(field.get())->ConfirmCompositionText(false);
    }
    if (!CommitCell()) return false;
    if (!length_drafts_.empty()) {
      const auto& [index, draft] = *length_drafts_.begin();
      if (grid_ && grid_->ContainsCell(index))
        EnsureSheetField(index, page_)->RevealSelection(draft.after);
      Message(IDS_CROFFICE_CELL_TOO_LONG);
      return false;
    }
    return true;
  }

  void QueueHistory(bool redo) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&EditorView::History, weak_.GetWeakPtr(), redo));
  }

  void DetachParagraphViews() {
    // Fields reference the blocks in the vector. Release them before any
    // insertion/erasure, including structural undo and redo.
    updating_ = true;
    reflow_timer_.Stop();
    pagination_timer_.Stop();
    opening_layout_.reset();
    reflow_pending_ = false;
    while (!live_pages_.empty())
      RemoveWordPage(live_pages_.begin(), pages_[live_pages_.begin()->first]);
    typing_.cursor.reset();
  }

  void ShowParagraphChange(Cursor cursor) {
    IndexFields();
    // An insertion shifts indices, but paragraphs outside this source keep
    // their measured lines. The next paragraph can share boundary spacing.
    auto group = std::ranges::equal_range(document_->blocks, document_->blocks[cursor.block].source_index,
                                          {}, &Block::source_index);
    size_t first = group.begin() - document_->blocks.begin();
    size_t following = document_->blocks.end() - group.end();
    if (metrics_.size() >= first + following) {
      auto at = metrics_.erase(metrics_.begin() + first, metrics_.end() - following);
      metrics_.insert(at, group.size(), WordMetrics{});
      if (following) metrics_[first + group.size()].width = 0;
      for (size_t i = first + group.size(); i < metrics_.size(); ++i)
        if (document_->blocks[i].num_id) metrics_[i].width = 0;
    } else {
      metrics_.clear();
    }
    RebuildPages();
    SetWordCanvasSize();
    scroll_->DeprecatedLayoutImmediately();
    active_ = cursor.block;
    active_page_ = PageForBlock(cursor.block, cursor.selection.end());
    EnsureWordPage(active_page_);
    WordFieldAt(cursor.block, active_page_, cursor.selection.end())->RevealSelection(cursor.selection);
    SyncWordViewport();
    UpdatePosition();
    updating_ = false;
    UpdateControls();
  }

  void DetachSheetFields() {
    slide_pane_->Reset();
    updating_ = true;
    active_.reset();
    slide_markers_.clear();
    selected_shape_.reset();
    slide_frames_.clear();
    slide_hosts_.clear();
    fragments_.clear();
    fields_.clear();
    grid_ = nullptr;
    scaled_sheet_ = nullptr;
    scroll_->SetContents(nullptr);
  }

  void RedrawSheet(size_t section, size_t block) {
    RebuildPages();
    if (block < document_->blocks.size() && document_->blocks[block].section == section)
      page_ = PageForBlock(block);
    else {
      auto page = std::ranges::lower_bound(pages_, section, {}, &BlockPage::section);
      page_ = page == pages_.end() ? 0 : static_cast<size_t>(page - pages_.begin());
    }
    DrawPage();
    updating_ = false;
    UpdateControls();
  }

  template <typename Apply>
  void ApplySheetStructure(Apply apply) {
    const size_t section = pages_[page_].section;
    const auto origin = SheetViewport().origin();
    std::optional<CellAddress> selected;
    gfx::Range selection;
    auto* previous = ActiveField();
    const bool focused = previous && previous->HasFocus();
    if (previous) {
      const auto& cell = document_->blocks[previous->index];
      selected = CellAddress{cell.row, cell.column};
      selection = previous->DocumentSelection();
    }
    DetachSheetFields();
    apply();
    const size_t index = selected ? document_->CellPosition(section, *selected) : document_->blocks.size();
    RedrawSheet(section, index);
    if (grid_) {
      grid_->TakeOpeningOffset();
      if (selected && grid_->ContainsCell(index)) {
        const auto& cell = document_->blocks[index];
        if (cell.row == selected->row && cell.column == selected->column) {
          grid_->Materialize(index);
          FieldFocused(index, page_);
          if (auto* field = ActiveField()) {
            if (focused) field->RequestFocus();
            const size_t end = field->GetText().size();
            field->SelectDocumentRange(gfx::Range(std::min<size_t>(selection.start(), end),
                                                  std::min<size_t>(selection.end(), end)));
          }
        }
      }
      ScrollSheet(origin);
      grid_->UpdateViewport(SheetViewport());
    }
  }

  struct ContentsHistory {
    std::unique_ptr<OfficeDocument> document;
    uint64_t revision, last_edit;
    std::optional<Cursor> cursor;
  };
  bool CanRedoContents() const {
    return !contents_redo_.empty() && document_->revision() == contents_redo_.back().revision &&
        document_->last_edit() == contents_redo_.back().last_edit;
  }
  void UpdateContents(bool entire) {
    if (!FinishComposition()) return;
    if (opening_layout_ || reflow_pending_) Reflow();
    TocUpdate update{entire};
    for (size_t i = 0; i < document_->blocks.size(); ++i) {
      update.pages.push_back(pages_[PageForBlock(i, 0)].number.label);
      if (entire) continue;
      for (const auto& run : document_->blocks[i].runs) {
        if (run.toc_page && run.field_code == "PAGEREF" && references_.contains(run.field_target))
          update.bookmark_pages.emplace(std::make_pair(run.field_target, run.field_number),
              PageFieldText(run, {}, FieldPageCount(), references_));
      }
    }
    DocumentEdits action;
    action.toc = std::move(update);
    ApplyPackageAction(std::move(action), IDS_CROFFICE_TOC_FAILED);
  }
  void ApplyPackageAction(DocumentEdits action, int failure, std::optional<Cursor> restore = {}) {
    busy_ = true;
    CancelAiCommand();
    ++script_epoch_;
    UpdateControls();
    base::ThreadPool::PostTaskAndReplyWithResult(FROM_HERE, {base::TaskPriority::USER_VISIBLE},
        base::BindOnce(&OfficeDocument::ApplyPackageAction, document_->snapshot, document_->Changes(), std::move(action)),
        base::BindOnce(&EditorView::ContentsUpdated, weak_.GetWeakPtr(), failure, restore));
  }
  void ContentsUpdated(int failure, std::optional<Cursor> restore, std::unique_ptr<OfficeDocument> next) {
    busy_ = false;
    if (!next) {
      Message(failure);
      if (close_pending_) host_->ResumeClose();
      return;
    }
    if (!next->snapshot) {
      Message(0);
      if (close_pending_) host_->ResumeClose();
      return;
    }
    next->updated_contents |= document_->updated_contents;
    next->path = document_->path;
    next->digest = document_->digest;
    contents_redo_.clear();
    contents_undo_.push_back({std::move(document_), 0, 0, restore});
    InstallDocument(std::move(next), true, restore);
  }

  void History(bool redo) {
    if (!document_ || (busy_ && !saving_) || close_pending_)
      return;
    if (!FinishComposition()) return;
    typing_.cursor.reset();
    if (!saving_ && ((redo && CanRedoContents()) || (!redo && !document_->can_undo() && !contents_undo_.empty()))) {
      auto& from = redo ? contents_redo_ : contents_undo_;
      auto& to = redo ? contents_undo_ : contents_redo_;
      auto next = std::move(from.back().document);
      auto cursor = from.back().cursor;
      from.pop_back();
      to.push_back({std::move(document_), next->revision(), next->last_edit(), cursor});
      InstallDocument(std::move(next), true, cursor);
      return;
    }
    if (auto id = document_->CheckboxHistory(redo)) {
      if (redo) document_->Redo();
      else document_->Undo();
      RefreshCheckbox(*id);
      return;
    }
    if (document_->WorksheetHistory(redo)) {
      const size_t current = pages_[page_].section;
      DetachSheetFields();
      if (redo) document_->Redo();
      else document_->Undo();
      SyncSheetTabs();
      const size_t sheet = redo ? document_->visible_sheets.back() : std::min(current, document_->visible_sheets.back());
      RedrawSheet(sheet, document_->blocks.size());
      return;
    }
    if (document_->ScriptHistory(redo)) {
      const bool structural = document_->StructuralHistory(redo);
      if (structural) {
        DetachParagraphViews();
        metrics_.clear();
      }
      const auto cursor = redo ? document_->Redo() : document_->Undo();
      if (structural) ShowParagraphChange(*cursor);
      else RefreshScriptDocument(*cursor);
      return;
    }
    if (document_->PageHistory(redo)) {
      if (redo) document_->Redo();
      else document_->Undo();
      ReflowWithPages({}, true);
      UpdateControls();
      return;
    }
    auto part = document_->StoryHistory(redo);
    if (!part.empty()) {
      if (redo) document_->Redo();
      else document_->Undo();
      ReflowWithPages({}, true);
      return;
    }
    const bool structure = document_->StructuralHistory(redo);
    if (structure && document_->format == "xlsx") {
      ApplySheetStructure([&] {
        if (redo) document_->Redo();
        else document_->Undo();
      });
      return;
    }
    if (structure && document_->format != "docx") {
      const size_t section = pages_[page_].section;
      DetachSheetFields();
      const auto cursor = redo ? document_->Redo() : document_->Undo();
      RedrawSheet(section, cursor ? cursor->block : document_->blocks.size());
      if (cursor && document_->format == "pptx")
        EnsureSheetField(cursor->block, page_, cursor->selection.end())->RevealSelection(cursor->selection);
      return;
    }
    if (structure) DetachParagraphViews();
    auto cursor = redo ? document_->Redo() : document_->Undo();
    if (!cursor) {
      if (document_->format == "pptx") { RefreshSlideFills(); UpdateControls(); }
      return;
    }
    if (structure) {
      ShowParagraphChange(*cursor);
      return;
    }
    updating_ = true;
    RefreshFields(cursor->block);
    if (document_->format == "xlsx") RefreshFormulaDisplays();
    if (cursor->block < metrics_.size()) metrics_[cursor->block].width = 0;
    if (document_->format == "docx") {
      Reflow();
      const size_t target = PageForBlock(cursor->block, cursor->selection.end());
      EnsureWordPage(target);
      live_pages_.at(target)->DeprecatedLayoutImmediately();
    } else if (!fields_.contains({cursor->block, page_}) ||
               (document_->format == "pptx" && (document_->blocks[cursor->block].slide_columns > 1 ||
                                                 document_->blocks[cursor->block].slide_anchor_center))) {
      page_ = PageForBlock(cursor->block, cursor->selection.end());
      DrawPage();
    }
    active_page_ = PageForBlock(cursor->block, cursor->selection.end());
    auto* field = document_->format == "docx" ? WordFieldAt(cursor->block, active_page_, cursor->selection.end()) : EnsureSheetField(cursor->block, active_page_, cursor->selection.end());
    active_ = cursor->block;
    field->RevealSelection(cursor->selection);
    if (document_->format == "docx") FollowCaret();
    updating_ = false;
    UpdateControls();
  }

  ParagraphField* FormattingTarget() {
    if (!document_ || (document_->format != "docx" && document_->format != "pptx") ||
        (busy_ && !saving_) || close_pending_ || !FinishComposition()) return nullptr;
    auto* field = ActiveField();
    return field && !field->GetReadOnly() ? field : nullptr;
  }

  void ChooseTable() {
    auto* field = FormattingTarget();
    if (!field) return;
    Cursor where{field->index, field->DocumentSelection()};
    ui::DialogModel::Builder dialog;
    dialog.SetTitle(GetStringUTF16(IDS_CROFFICE_INSERT_TABLE));
    dialog.AddTextfield(kTableColumns, GetStringUTF16(IDS_CROFFICE_TABLE_COLUMNS), u"2");
    dialog.AddTextfield(kTableRows, GetStringUTF16(IDS_CROFFICE_TABLE_ROWS), u"2");
    dialog.AddOkButton(base::BindRepeating([](base::WeakPtr<EditorView> editor,
        std::shared_ptr<const PackageData> snapshot, uint64_t revision, Cursor cursor, ui::DialogModel* model) {
      if (!editor || !editor->document_ || editor->document_->snapshot != snapshot ||
          editor->document_->revision() != revision || editor->close_pending_) return true;
      int rows, columns;
      if (!base::StringToInt(model->GetTextfieldByUniqueId(kTableRows)->text(), &rows) ||
          !base::StringToInt(model->GetTextfieldByUniqueId(kTableColumns)->text(), &columns) ||
          !editor->document_->CanInsertTable(cursor.block, rows, columns)) return false;
      editor->DetachParagraphViews();
      editor->ShowParagraphChange(editor->document_->InsertTable(cursor, rows, columns));
      return true;
    }, weak_.GetWeakPtr(), document_->snapshot, document_->revision(), where, dialog.model()));
    dialog.AddCancelButton(base::DoNothing());
    auto modal = views::BubbleDialogModelHost::CreateModal(dialog.Build(), ui::mojom::ModalType::kWindow);
    views::DialogDelegate::CreateDialogWidget(std::move(modal), GetWidget()->GetNativeWindow(),
                                             GetWidget()->GetNativeView())->Show();
  }

  void ApplyStyle(std::string id) {
    auto* field = FormattingTarget();
    if (!field || !IsWordDocument() || busy_ || script_running_ ||
        !document_->paragraph_style_names.contains(id) || document_->blocks[field->index].style == id) return;
    DocumentEdits action;
    action.paragraph_style.emplace(field->index, std::move(id));
    ApplyPackageAction(std::move(action), IDS_CROFFICE_STYLE_FAILED, Cursor{field->index, field->DocumentSelection()});
  }

  void AdjustParagraph(int command, int spacing) {
    auto* field = FormattingTarget();
    if (!field || !IsWordDocument()) return;
    const auto& block = document_->blocks[field->index];
    ParagraphPatch patch;
    using P = ParagraphProperty;
    if (command == IDS_CROFFICE_LINE_SPACING) {
      patch[P::kMultiple] = spacing;
    } else if (command == IDS_CROFFICE_INCREASE_INDENT || command == IDS_CROFFICE_DECREASE_INDENT) {
      const int step = (block.default_tab > 0 ? block.default_tab : 48) * 15;
      const int delta = command == IDS_CROFFICE_INCREASE_INDENT ? step : -step;
      patch[block.bidi ? P::kRight : P::kLeft] = std::clamp(WordSideIndent(block, block.bidi) * 15 + delta, 0, 31680);
    } else {
      const int delta = command == IDS_CROFFICE_INCREASE_SPACING ? 60 : -60;
      patch[P::kBefore] = std::clamp(WordSpacingPixels(block, true) * 15 + delta, 0, 31680);
      patch[P::kAfter] = std::clamp(WordSpacingPixels(block, false) * 15 + delta, 0, 31680);
    }
    document_->FormatParagraph({field->index, field->DocumentSelection()}, patch);
    FinishFormat(field);
  }

  void Align(std::string alignment) {
    auto* field = FormattingTarget();
    if (!field) return;
    document_->SetAlignment({field->index, field->DocumentSelection()}, std::move(alignment));
    FinishFormat(field);
  }

  void Format(const CharacterFormat& format) {
    auto* field = FormattingTarget();
    if (!field) return;
    const auto range = field->DocumentSelection();
    if (range.is_empty()) {
      if (!typing_.At(field->index, range)) typing_.format = {};
      typing_.cursor = Cursor{field->index, range};
      if (format.bold) typing_.format.bold = format.bold;
      if (format.italic) typing_.format.italic = format.italic;
      if (format.underline) typing_.format.underline = format.underline;
      if (format.strike) typing_.format.strike = format.strike;
      if (format.rgb) typing_.format.rgb = format.rgb;
      if (format.highlight) typing_.format.highlight = format.highlight;
      if (format.family) typing_.format.family = format.family;
      if (format.half_points) typing_.format.half_points = format.half_points;
      field->RequestFocus();
      UpdateControls();
      return;
    }
    typing_.cursor.reset();
    document_->ApplyFormat({field->index, range}, format);
    FinishFormat(field);
  }

  void FinishFormat(ParagraphField* field) {
    if (*active_ < metrics_.size()) metrics_[*active_].width = 0;
    RefreshFields(*active_);
    field->RequestFocus();
    if (document_->format == "docx") {
      reflow_pending_ = true;
      reflow_timer_.Start(FROM_HERE, base::Milliseconds(180), this, &EditorView::Reflow);
    } else if (field->fragment()) {
      base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(FROM_HERE,
          base::BindOnce(&EditorView::ReflowSlideColumns, weak_.GetWeakPtr(), page_,
                         std::make_unique<views::ViewTracker>(field)));
    }
    UpdateControls();
  }

  bool HandleKeyEvent(views::Textfield* sender, const ui::KeyEvent& key) override {
    if (grid_ && !sender->IsIMEComposing() && grid_->ShowNote(key, sender)) return true;
    auto* fragment = static_cast<ParagraphField*>(sender);
    if (fragment->fragment() && key.type() == ui::EventType::kKeyPressed && !key.IsAltDown() &&
        !key.IsControlDown() && !key.IsShiftDown() && !sender->IsIMEComposing() && sender->GetSelectedRange().is_empty()) {
      const auto offset = fragment->DocumentSelection().end();
      const auto& paragraph = document_->blocks[fragment->index];
      const bool rtl = paragraph.slide_rtl.value_or(paragraph.bidi);
      const auto local = fragment->LocalArrow(key.key_code());
      const bool back = local == ui::VKEY_BACK || local == (rtl ? ui::VKEY_RIGHT : ui::VKEY_LEFT);
      const bool forward = local == ui::VKEY_DELETE || local == (rtl ? ui::VKEY_LEFT : ui::VKEY_RIGHT);
      const bool erase = key.key_code() == ui::VKEY_DELETE || key.key_code() == ui::VKEY_BACK;
      const size_t length = document_->blocks[fragment->index].Text().size();
      if ((back && offset && !sender->GetSelectedRange().end()) ||
          (forward && offset < length && sender->GetSelectedRange().end() == sender->GetText().size())) {
        const size_t location = back ? offset - 1 : offset;
        size_t page = PageForBlock(fragment->index, location);
        if (document_->format == "docx") EnsureWordPage(page);
        auto* next = WordFieldAt(fragment->index, page, location);
        if (next && next != fragment) {
          next->RevealSelection(gfx::Range(offset));
          if (erase && !next->GetReadOnly())
            next->RunEditingCommand(back ? ui::TextEditCommand::DELETE_BACKWARD : ui::TextEditCommand::DELETE_FORWARD);
          return true;
        }
      }
    }
    if (key.type() == ui::EventType::kKeyPressed && key.key_code() == ui::VKEY_J &&
        key.IsControlDown() && key.IsAltDown() && !key.IsShiftDown() &&
        IsCommandIdEnabled(IDS_CROFFICE_RUN_SCRIPT)) {
      ChooseScript();
      return true;
    }
    if (document_ && document_->format == "xlsx" && key.type() == ui::EventType::kKeyPressed &&
        !sender->IsIMEComposing()) {
      auto* field = static_cast<ParagraphField*>(sender);
      if (key.key_code() == ui::VKEY_DOWN && key.IsAltDown() && !field->GetReadOnly()) {
        if (auto* button = views::AsViewClass<CellListButton>(field->parent()->children().back())) {
          button->Open(key);
          return true;
        }
      }
      if (field->length_draft && key.key_code() == ui::VKEY_ESCAPE) {
        length_drafts_.erase(field->index);
        field->length_draft = false;
        field->RefreshDisplay();
        Message(0);
        return true;
      }
      if (field->length_draft && key.key_code() == ui::VKEY_RETURN && !key.IsAltDown()) {
        Message(IDS_CROFFICE_CELL_TOO_LONG);
        return true;
      }
      if (draft_ && key.key_code() == ui::VKEY_ESCAPE) { CancelCell(); return true; }
      const bool tab = key.key_code() == ui::VKEY_TAB && !key.IsControlDown() && !key.IsAltDown();
      if (tab || (key.key_code() == ui::VKEY_RETURN && !key.IsAltDown())) {
        if (field->length_draft) { Message(IDS_CROFFICE_CELL_TOO_LONG); return true; }
        const auto& cell = document_->blocks[static_cast<ParagraphField*>(sender)->index];
        if (!CommitCell()) return true;
        if (auto address = grid_->AdjacentCell(field->index, tab, key.IsShiftDown()))
          QueueSheetAddress(cell.section, *address, true);
        return true;
      }
    }
    if (document_ && document_->format == "xlsx" && key.type() == ui::EventType::kKeyPressed &&
        key.key_code() == ui::VKEY_DELETE && !key.IsControlDown() && !key.IsAltDown() &&
        !key.IsShiftDown() && !sender->IsIMEComposing() && !sender->GetReadOnly() &&
        sender->GetText().empty() && (!busy_ || saving_) && !close_pending_) {
      const size_t index = static_cast<ParagraphField*>(sender)->index;
      const Block& block = document_->blocks[index];
      if (document_->worksheet_styles[block.section].Validation({block.row, block.column})) {
        draft_ = CellDraft{{index, gfx::Range(0)}, gfx::Range(0), {}};
        CommitCell();
      } else document_->Edit({index, gfx::Range(0)}, gfx::Range(0), {});
      RefreshFormulaDisplays();
      UpdateControls();
      return true;
    }
    if (document_ && (document_->format == "docx" || document_->format == "pptx") &&
        key.type() == ui::EventType::kKeyPressed && !key.IsControlDown() && !key.IsAltDown() && !key.IsShiftDown() && !sender->IsIMEComposing() &&
        !sender->GetReadOnly() && (!busy_ || saving_) && !close_pending_) {
      const size_t index = static_cast<ParagraphField*>(sender)->index;
      const auto range = static_cast<ParagraphField*>(sender)->DocumentSelection();
      const bool split = key.key_code() == ui::VKEY_RETURN;
      size_t right = index;
      if (key.key_code() == ui::VKEY_DELETE && range.end() == document_->blocks[index].Text().size()) ++right;
      const bool boundary = (key.key_code() == ui::VKEY_BACK && !range.start()) ||
                            (key.key_code() == ui::VKEY_DELETE && right > index);
      const bool join = boundary && range.is_empty() && right && right < document_->blocks.size() &&
          document_->blocks[right - 1].SameParagraphSource(document_->blocks[right]);
      if (split || join) {
        if (document_->format == "pptx") {
          const size_t section = document_->blocks[index].section;
          DetachSheetFields();
          Cursor after = split ? document_->Split({index, range}) : document_->Join({index, range}, right);
          RedrawSheet(section, after.block);
          EnsureSheetField(after.block, page_, after.selection.end())->RevealSelection(after.selection);
          return true;
        }
        const bool continue_typing = split && typing_.At(index, range);
        DetachParagraphViews();
        Cursor after = split ? document_->Split({index, range}) : document_->Join({index, range}, right);
        if (continue_typing && document_->blocks[after.block].style == document_->blocks[index].style)
          typing_.cursor = after;
        ShowParagraphChange(after);
        return true;
      }
    }
    if (key.type() != ui::EventType::kKeyPressed || !key.IsControlDown() ||
        key.IsAltDown() || close_pending_)
      return false;
    if (busy_ && !saving_) return false;
    if (document_ && document_->format == "xlsx" && !key.IsShiftDown()) {
      switch (key.key_code()) {
        case ui::VKEY_B: FormatSheetCell(CellFormatCommand::kBold); return true;
        case ui::VKEY_I: FormatSheetCell(CellFormatCommand::kItalic); return true;
        case ui::VKEY_U: FormatSheetCell(CellFormatCommand::kUnderline); return true;
        default: break;
      }
    }
    if (key.key_code() == ui::VKEY_B || key.key_code() == ui::VKEY_I) OnBeforeUserAction(sender);
    switch (key.key_code()) {
      case ui::VKEY_U: {
        if (!document_ || (document_->format != "docx" && document_->format != "pptx") || key.IsShiftDown() || sender->GetReadOnly() ||
            sender->IsIMEComposing()) return false;
        OnBeforeUserAction(sender);
        const auto range = fragment->DocumentSelection();
        const auto& block = document_->blocks[fragment->index];
        bool underlined = true;
        if (range.is_empty()) {
          const auto* typing = typing_.At(fragment->index, range);
          const auto value = typing && typing->underline ? *typing->underline : block.TypingAt(range.end()).underline;
          underlined = value != Run::Underline::kNone;
        } else {
          size_t offset = 0;
          for (const auto& run : block.runs) {
            if (offset < range.GetMax() && offset + run.text.size() > range.GetMin() &&
                run.underline == Run::Underline::kNone) underlined = false;
            offset += run.text.size();
          }
        }
        Format({.underline = underlined ? Run::Underline::kNone : Run::Underline::kSingle});
        return true;
      }
      case ui::VKEY_B: UpdateControls(); writer_tools_->ToggleBold(); return true;
      case ui::VKEY_I: UpdateControls(); writer_tools_->ToggleItalic(); return true;
      case ui::VKEY_Z: QueueHistory(key.IsShiftDown()); return true;
      case ui::VKEY_Y: QueueHistory(true); return true;
      case ui::VKEY_S:
        if (saving_) {
          if (!key.IsShiftDown()) save_again_ = true;
          return true;
        }
        if (key.IsShiftDown()) ChooseSave(); else Save();
        return true;
      case ui::VKEY_N: ExecuteCommand(IDS_CROFFICE_NEW); return true;
      case ui::VKEY_O: ExecuteCommand(IDS_CROFFICE_OPEN); return true;
      default: return false;
    }
  }

  void NewDocument() { host_->OpenTab(base::FilePath()); }

  struct ScriptTarget {
    uint64_t epoch;
    uint64_t revision;
    uint64_t calculation;
    size_t cell_generation;
    size_t section;
    Cursor cursor;
    std::optional<CharacterFormat> typing;
    gfx::Range word_line = gfx::Range::InvalidRange();
    std::shared_ptr<const WordScriptPage> ai_page;
  };

  ScriptTarget CaptureCommandTarget(size_t section) {
    auto* field = ActiveField();
    Cursor cursor = field ? Cursor{field->index, field->DocumentSelection()} : Cursor{SIZE_MAX, gfx::Range(0)};
    const auto* style = typing_.At(cursor.block, cursor.selection);
    return {++script_epoch_, document_->revision(), document_->calculation_generation(),
            document_->sheet_cell_generation(), section, cursor, style ? std::optional(*style) : std::nullopt,
            gfx::Range::InvalidRange(), nullptr};
  }

  bool ScriptTargetCurrent(const ScriptTarget& target, bool check_cell_text = true) const {
    auto* field = ActiveField();
    if (target.epoch != script_epoch_ || !GetVisible() || busy_ || close_pending_ ||
        !document_ || target.revision != document_->revision()) return false;
    if (document_->format == "xlsx") {
      if (target.calculation != document_->calculation_generation() ||
          target.cell_generation != document_->sheet_cell_generation() ||
          pages_.empty() || pages_[page_].section != target.section || draft_ || !length_drafts_.empty()) return false;
      if (!field) return target.cursor.block == SIZE_MAX;
      // Moving focus to the command dialog can switch a cell from raw text to its display value.
      if (!check_cell_text) return field->index == target.cursor.block && !field->IsIMEComposing();
    }
    if (target.ai_page && target.cursor.block == SIZE_MAX) return !field;
    if (!field || field->IsIMEComposing() ||
        field->index != target.cursor.block || field->DocumentSelection() != target.cursor.selection) return false;
    const auto* style = typing_.At(field->index, field->DocumentSelection());
    return style ? target.typing && *target.typing == *style : !target.typing;
  }

  struct ScriptRequest {
    ScriptTarget target;
    WordScriptPage page;
  };

  WordScriptPage CaptureScriptPage() const {
    const size_t index = PageAt(scroll_->GetVisibleRect().y());
    const auto& layout = pages_[index];
    WordScriptPage page{index + 1, layout.section, {}, {}};
    for (const auto& p : pages_)
      if (p.first_in_section) page.first_even.try_emplace(p.section, p.number.value % 2 == 0);
    for (const auto& piece : layout.pieces) {
      if (piece.repeated || piece.bounds.IsEmpty()) continue;
      const size_t end = std::min({piece.visible_text_end, piece.text_end,
                                   document_->blocks[piece.block].Text().size()});
      if (piece.first_character > end) continue;
      auto& ranges = page.ranges[piece.block];
      if (!ranges.empty() && piece.first_character <= ranges.back().end())
        ranges.back().set_end(std::max<size_t>(ranges.back().end(), end));
      else ranges.emplace_back(piece.first_character, end);
    }
    return page;
  }

  void OpenAiCommand() {
    if (!ai_button_->GetEnabled() || !FinishComposition()) return;
    auto* field = ActiveField();
    const bool worksheet = document_->format == "xlsx";
    auto target = CaptureCommandTarget(pages_[page_].section);
    if (!worksheet) {
      target.ai_page = std::make_shared<WordScriptPage>(CaptureScriptPage());
      if (field) target.word_line = field->CaretLineRange();
    }
    ui::DialogModel::Builder dialog;
    dialog.SetTitle(GetStringUTF16(IDS_CROFFICE_AI_COMMAND));
    dialog.AddTextfield(kAiInstruction, GetStringUTF16(worksheet ? IDS_CROFFICE_AI_SHEET_HINT :
                                                       IDS_CROFFICE_AI_WORD_HINT), u"");
    dialog.SetInitiallyFocusedField(kAiInstruction);
    dialog.AddOkButton(base::BindRepeating([](base::WeakPtr<EditorView> editor, ScriptTarget target,
        bool worksheet, ui::DialogModel* model) {
      return !editor || editor->SendAiCommand(target, worksheet, model);
    }, weak_.GetWeakPtr(), target, worksheet, dialog.model()));
    dialog.AddCancelButton(base::DoNothing());
    auto* parent = GetWidget();
    const int dialog_width = base::ClampRound(parent->GetWindowBoundsInScreen().width() * 0.618);
    auto modal = views::BubbleDialogModelHost::CreateModal(
        dialog.Build(), ui::mojom::ModalType::kWindow, /*autosize=*/false);
    modal->set_fixed_width(dialog_width);
    auto* widget = views::DialogDelegate::CreateDialogWidget(
        std::move(modal), parent->GetNativeWindow(), parent->GetNativeView());
    widget->CenterWindow(gfx::Size(dialog_width, widget->GetWindowBoundsInScreen().height()));
    widget->Show();
    WarmUpQwenCommand(worksheet);
  }

  bool SendAiCommand(ScriptTarget target, bool worksheet, ui::DialogModel* dialog) {
    auto input = base::TrimWhitespace(dialog->GetTextfieldByUniqueId(kAiInstruction)->text(), base::TRIM_ALL);
    if (input.empty()) return false;
    if (input.size() > 2048) {
      Message(IDS_CROFFICE_AI_TOO_LONG);
      return true;
    }
    if (!ScriptTargetCurrent(target, false)) {
      Message(IDS_CROFFICE_AI_STALE);
      return true;
    }
    script_running_ = true;
    ai_button_->SetText(GetStringUTF16(IDS_CROFFICE_AI_WORKING));
    Message(0);
    ai_request_ = InterpretQwenCommand(worksheet, base::UTF16ToUTF8(input),
        base::BindOnce(&EditorView::AiCommandFinished, weak_.GetWeakPtr(), target, base::TimeTicks::Now()));
    return true;
  }

  void CancelAiCommand() {
    if (!ai_request_) return;
    CancelQwenCommand(std::exchange(ai_request_, 0));
    script_running_ = false;
    ai_button_->SetText(GetStringUTF16(IDS_CROFFICE_AI_COMMAND));
  }

  void CommitAiArea(ScriptTarget target, Cursor before, DocumentScriptResult prepared) {
    if (!ScriptTargetCurrent(target, false)) { Message(IDS_CROFFICE_AI_STALE); return; }
    if (!document_->CommitScriptEdits(before, prepared.cursor, std::move(prepared.paragraphs),
                                      std::move(prepared.word_edits))) {
      Message(IDS_CROFFICE_SCRIPT_FAILED);
      return;
    }
    if (document_->revision() == target.revision) { Message(IDS_CROFFICE_AI_UNCHANGED); return; }
    typing_.cursor.reset();
    if (target.cursor.block != SIZE_MAX) RefreshScriptDocument(prepared.cursor);
    else ReflowWithPages({}, true);
    UpdateControls();
    Message(IDS_CROFFICE_AI_APPLIED);
  }

  void ApplyAiArea(ScriptTarget target, const QwenAreaEdit& edit) {
    if (!target.ai_page || document_->filling_forms || document_->blocks.empty()) {
      Message(IDS_CROFFICE_AI_STALE);
      return;
    }
    Cursor before = target.cursor;
    if (before.block == SIZE_MAX) {
      if (edit.target.sections == QwenArea::Sections::kCurrent) {
        Message(IDS_CROFFICE_AI_SELECT_TEXT);
        return;
      }
      before = {target.ai_page->ranges.empty() ? 0 : target.ai_page->ranges.begin()->first, gfx::Range(0)};
    }
    auto result = PrepareWordAreaEdit(*document_, *target.ai_page, before, edit);
    if (!result.error.empty()) { Message(result.error_message); return; }
    if (!result.replaces_rich_story && !result.word_edits.stories.enable_even_headers) {
      CommitAiArea(std::move(target), before, std::move(result));
      return;
    }
    ui::DialogModel::Builder dialog;
    dialog.SetTitle(GetStringUTF16(IDS_CROFFICE_AI_COMMAND));
    if (result.word_edits.stories.enable_even_headers)
      dialog.AddParagraph(ui::DialogModelLabel(GetStringUTF16(IDS_CROFFICE_AI_ENABLE_EVEN)));
    if (result.replaces_rich_story)
      dialog.AddParagraph(ui::DialogModelLabel(GetStringUTF16(IDS_CROFFICE_AI_REPLACE_STORY)));
    dialog.AddOkButton(base::BindOnce(&EditorView::CommitAiArea, weak_.GetWeakPtr(),
                                      std::move(target), before, std::move(result)));
    dialog.AddCancelButton(base::DoNothing());
    auto modal = views::BubbleDialogModelHost::CreateModal(dialog.Build(), ui::mojom::ModalType::kWindow);
    views::DialogDelegate::CreateDialogWidget(std::move(modal), GetWidget()->GetNativeWindow(),
                                             GetWidget()->GetNativeView())->Show();
  }

  void AiCommandFinished(ScriptTarget target, base::TimeTicks submitted, QwenResult result) {
    ai_request_ = 0;
    script_running_ = false;
    ai_button_->SetText(GetStringUTF16(IDS_CROFFICE_AI_COMMAND));
    if (target.epoch != script_epoch_) { UpdateControls(); return; }
    if (!ScriptTargetCurrent(target, false)) { Message(IDS_CROFFICE_AI_STALE); return; }
    if (!result.has_value()) { Message(result.error()); return; }
    if (auto* area = std::get_if<QwenAreaEdit>(&*result)) {
      ApplyAiArea(std::move(target), *area);
      return;
    }
    if (auto* formula = std::get_if<SheetCommand>(&*result)) {
      auto snapshot = document_->SheetScriptSnapshot();
      const CellAddress address = formula->target.value();
      bool changed = false;
      if (!snapshot->SetScriptCell(target.section, address, base::UTF8ToUTF16("=" + formula->Formula()),
                                   CellInputType::kFormula, changed)) {
        Message(IDS_CROFFICE_AI_CELL_REJECTED);
        return;
      }
      if (changed) {
        ScriptCells cells;
        cells[{target.section, address}] = std::move(snapshot->blocks.at(snapshot->CellPosition(target.section, address)));
        ApplySheetStructure([&] { document_->CommitScriptCells(std::move(cells)); });
      }
    } else {
      auto cursor = target.cursor;
      const auto& edit = std::get<QwenWordEdit>(*result);
      if (!ActiveField()) { Message(IDS_CROFFICE_AI_SELECT_TEXT); return; }
      if (ActiveField()->GetReadOnly() || document_->filling_forms) { Message(IDS_CROFFICE_AI_STALE); return; }
      const auto text = document_->blocks.at(cursor.block).Text();
      gfx::Range range = cursor.selection;
      switch (edit.scope) {
        case QwenWordEdit::Scope::kSelection:
          if (range.is_empty()) { Message(IDS_CROFFICE_AI_SELECT_TEXT); return; }
          break;
        case QwenWordEdit::Scope::kParagraph:
          range = gfx::Range(0, text.size());
          break;
        case QwenWordEdit::Scope::kLine:
          range = target.word_line;
          break;
      }
      const size_t start = range.GetMin(), end = range.GetMax();
      if (!range.IsValid() || end > text.size()) { Message(IDS_CROFFICE_AI_STALE); return; }
      const auto selected = std::u16string_view(text).substr(start, end - start);
      std::vector<gfx::Range> matches;
      if (edit.append_at_end) matches.emplace_back(end);
      else if (edit.match.empty()) matches.emplace_back(start, end);
      else {
        for (size_t pos = selected.find(edit.match); pos != selected.npos;
             pos = selected.find(edit.match, pos + edit.match.size())) {
          matches.emplace_back(start + pos, start + pos + edit.match.size());
        }
      }
      if (matches.empty()) { Message(IDS_CROFFICE_AI_NO_MATCH); return; }
      if (const auto* format = std::get_if<CharacterFormat>(&edit.change)) {
        document_->ApplyFormat(cursor, *format, matches);
      } else {
        const auto& replacement = std::get<std::u16string>(edit.change);
        if (replacement.size() && matches.size() > 65536 / replacement.size()) {
          Message(IDS_CROFFICE_AI_TOO_LONG);
          return;
        }
        cursor.selection = document_->ReplaceText(cursor, matches, replacement, nullptr);
      }
      if (target.revision != document_->revision()) {
        typing_.cursor.reset();
        RefreshScriptDocument(cursor);
      }
    }
    Message(target.revision == document_->revision() ? IDS_CROFFICE_AI_UNCHANGED : IDS_CROFFICE_AI_APPLIED);
    LOG(INFO) << "Qwen timing: submit_to_result_ms=" << (base::TimeTicks::Now() - submitted).InMilliseconds();
  }

  void ChooseScript() {
    if (pages_.empty() || script_running_ || picker_ || busy_ || close_pending_ || !FinishComposition()) return;
    auto* field = ActiveField();
    if (!field && document_->format != "xlsx") return;
    picker_ = ui::SelectFileDialog::Create(this, nullptr);
    if (!picker_) { Message(IDS_CROFFICE_SCRIPT_FAILED); return; }
    WordScriptPage page;
    if (document_->format == "docx") page = CaptureScriptPage();
    else page.section = pages_[page_].section;
    script_picker_ = ScriptRequest{CaptureCommandTarget(page.section), std::move(page)};
    types_ = {};
    types_.extensions = {{"js"}};
    UpdateControls();
    picker_->SelectFile(ui::SelectFileDialog::SELECT_OPEN_FILE, GetStringUTF16(IDS_CROFFICE_RUN_SCRIPT),
                        base::FilePath(), &types_, 1, "js", GetWidget()->GetNativeWindow());
  }

  void RefreshScriptDocument(Cursor cursor) {
    const auto* active_field = ActiveField();
    const bool visible_caret = active_field &&
        scroll_->GetVisibleRect().Intersects(active_field->CaretInCanvas(scroll_->contents()));
    // Update the focused text before reflow samples its caret for viewport restoration.
    RefreshFields(cursor.block);
    if (auto* field = ActiveField(); field && field->index == cursor.block)
      field->SelectDocumentRange(cursor.selection);
    ReflowWithPages({}, true);
    if (!pages_.empty()) {
      active_page_ = PageForBlock(cursor.block, cursor.selection.end());
      active_ = cursor.block;
      EnsureWordPage(active_page_);
      if (auto* field = WordFieldAt(cursor.block, active_page_, cursor.selection.end())) {
        if (visible_caret) field->RevealSelection(cursor.selection);
        else field->SelectDocumentRange(cursor.selection);
      }
    }
    UpdateControls();
  }

  void ScriptFinished(ScriptTarget target, DocumentScriptResult result) {
    script_running_ = false;
    if (target.epoch != script_epoch_) return;
    if (!ScriptTargetCurrent(target)) { Message(IDS_CROFFICE_SCRIPT_STALE); return; }
    if (!result.error.empty()) {
      LOG(ERROR) << "crOffice document script: " << result.error;
      const int message = result.error_message ? result.error_message : IDS_CROFFICE_SCRIPT_FAILED;
      status_->SetText(GetStringUTF16(message) + u"\n" + base::UTF8ToUTF16(result.error));
      UpdateControls();
      return;
    }
    if (result.history_redo) {
      History(*result.history_redo);
      UpdateControls();
      return;
    }
    if (document_->format == "xlsx") {
      if (!result.cells.empty())
        ApplySheetStructure([&] { document_->CommitScriptCells(std::move(result.cells)); });
      Message(0);
      UpdateControls();
      return;
    }
    const bool structural = !result.word_edits.inserted.empty();
    Cursor after = result.cursor;
    if (structural) {
      for (const auto& [anchor, cells] : result.word_edits.inserted)
        if (anchor < result.cursor.block) after.block += cells.size();
      DetachParagraphViews();
      metrics_.clear();
    }
    const uint64_t before = document_->revision();
    if (!document_->CommitScriptEdits(target.cursor, result.cursor, std::move(result.paragraphs),
                                      std::move(result.word_edits))) {
      if (structural) ShowParagraphChange(target.cursor);
      Message(IDS_CROFFICE_SCRIPT_FAILED);
      return;
    }
    typing_.cursor.reset();
    if (result.typing) {
      typing_.cursor = after;
      typing_.format = std::move(*result.typing);
    }
    if (structural) ShowParagraphChange(after);
    else if (document_->revision() != before) RefreshScriptDocument(after);
    UpdateControls();
    Message(0);
  }

  void ChooseOpen() { Choose(false); }
  void ChooseSave() { Choose(true); }

  void Choose(bool save) {
    if (picker_ || (save && (busy_ || !document_)))
      return;
    if (!FinishComposition()) return;
    choosing_save_ = save;
    types_ = {};
    types_.extensions = save ? std::vector<std::vector<std::string>>{{document_->format}}
                             : std::vector<std::vector<std::string>>{{"docx", "xlsx", "pptx"}};
    picker_ = ui::SelectFileDialog::Create(this, nullptr);
    if (!picker_) {
      Message(save ? IDS_CROFFICE_SAVE_ERROR : IDS_CROFFICE_OPEN_ERROR);
      return;
    }
    UpdateControls();
    picker_->SelectFile(save ? ui::SelectFileDialog::SELECT_SAVEAS_FILE
                             : ui::SelectFileDialog::SELECT_OPEN_MULTI_FILE,
                        GetStringUTF16(save ? IDS_CROFFICE_SAVE_AS : IDS_CROFFICE_OPEN),
                        save ? document_->path : base::FilePath(), &types_, 1,
                        save ? document_->format : "", GetWidget()->GetNativeWindow());
  }

  void FileSelected(const ui::SelectedFileInfo& file, int) override {
    if (script_picker_) {
      auto [target, page] = std::move(*script_picker_);
      script_picker_.reset();
      picker_.reset();
      if (close_pending_) { host_->ResumeClose(); return; }
      if (!ScriptTargetCurrent(target)) { Message(IDS_CROFFICE_SCRIPT_STALE); return; }
      script_running_ = true;
      RunDocumentScript(file.path(), *document_, std::move(page), target.cursor, target.typing,
          base::BindOnce(&EditorView::ScriptFinished, weak_.GetWeakPtr(), target));
      UpdateControls();
      return;
    }
    if (choosing_save_) {
      picker_.reset();
      Write(file.path());
    } else {
      MultiFilesSelected({file});
    }
  }

  void MultiFilesSelected(const std::vector<ui::SelectedFileInfo>& files) override {
    picker_.reset();
    for (const auto& file : files) host_->OpenTab(file.path());
    UpdateControls();
    if (close_pending_) host_->ResumeClose();
  }

  void FileSelectionCanceled() override {
    script_picker_.reset();
    picker_.reset();
    if (close_pending_) CancelPending();
    else UpdateControls();
  }

  std::optional<DocumentEdits::WorkbookTabs> ChangedWorkbookTabs() const {
    if (document_->can_save_workbook_view && !document_->opening_viewport && selected_sheet_tab_ &&
        *selected_sheet_tab_ < document_->visible_sheets.size()) {
      size_t first = pending_first_tab_.value_or(document_->opening_tab_slot.value_or(0));
      if (!pending_first_tab_ && !sheet_buttons_.empty() && sheet_buttons_.back()->width()) {
        const int left = base::ClampFloor(sheet_tab_scroll_->CurrentOffset().x());
        auto it = std::ranges::find_if(sheet_buttons_, [&](const auto& tab) { return tab->bounds().right() > left; });
        if (it != sheet_buttons_.end()) first = it - sheet_buttons_.begin();
      }
      first = std::min(first, document_->visible_sheets.size() - 1);
      const size_t active = document_->visible_sheets[*selected_sheet_tab_];
      DocumentEdits::WorkbookTabs tabs{active, document_->visible_sheets[first]};
      if (active != document_->opening_sheet || first != document_->opening_tab_slot.value_or(0)) return tabs;
    }
    return std::nullopt;
  }

  void Save() {
    if (!document_ || busy_)
      return;
    if (document_->path.empty())
      ChooseSave();
    else
      Write(document_->path);
  }

  void Write(base::FilePath destination) {
    if (busy_ || !document_)
      return;
    if (!FinishComposition()) return;
    if (host_->PathInUse(this, destination)) {
      Message(IDS_CROFFICE_PATH_IN_USE);
      return;
    }
    if (document_->manual_calculation && document_->calculate_on_save) {
      document_->RecalculateWorkbook();
      RefreshFormulaDisplays();
    }
    const uint64_t revision = document_->revision();
    const uint64_t generation = document_->calculation_generation();
    auto changes = document_->Changes();
    changes.workbook_tabs = ChangedWorkbookTabs();
    if (document_->format == "pptx" && !changes.blocks.empty()) {
      for (size_t i = 0; i < document_->blocks.size();) {
        const auto& block = document_->blocks[i];
        if (!block.fit_shape_to_text) { ++i; continue; }
        const auto body = SlideBodyAt(*document_, i);
        auto changed = std::ranges::find_if(body, [&](const Block& paragraph) {
          return changes.blocks.contains(paragraph.source_index);
        });
        if (changed != body.end()) {
          auto size = FittedSlideSize(body);
          if (size != block.bounds.size()) changes.blocks.at(changed->source_index).slide_size = size;
        }
        i += body.size();
      }
    }
    save_destination_ = destination;
    WordFieldValues fields;
    const bool layout_changed = !changes.blocks.empty() || !changes.pages.empty() ||
        !changes.stories.empty() || !changes.new_stories.empty();
    if (document_->format == "docx" && (document_->reliable_page_fields || !field_blocks_.empty() ||
        !document_->referenced_paragraphs.empty()) &&
        !document_->track_revisions && (layout_changed || document_->updated_contents)) {
      if (reflow_pending_ || opening_layout_) {
        reflow_timer_.Stop();
        Reflow();
      }
      std::map<std::string, std::set<size_t>> story_sections;
      for (size_t page = 0; page < pages_.size(); ++page)
        for (bool header : {false, true})
          if (auto part = StoryPart(pages_[page], header); !part.empty()) story_sections[part].insert(pages_[page].section);
      for (const auto& [part, sections] : story_sections) {
        auto story = document_->word_stories.find(part);
        if (story == document_->word_stories.end()) continue;
        for (const auto& block : story->second) {
          for (const auto& run : block.runs) {
            if (run.caption && run.caption->style_ref && !run.caption->locked) {
              std::optional<std::u16string> common;
              for (const auto& page : pages_) {
                if (StoryPart(page, true) != part && StoryPart(page, false) != part) continue;
                auto next = document_->StyleReference(run, page.first, page.end);
                if (!next || (common && *common != *next)) { common.reset(); break; }
                common = std::move(next);
              }
              if (!common || *common != run.text)
                changes.section_page_results[part][{block.source_index, run.origin}] = std::move(common);
              continue;
            }
            if (!document_->reliable_page_fields || (document_->updated_contents && run.toc_page) || run.section_field == Run::SectionField::kNone || run.story_suffix) continue;
            std::optional<std::u16string> value;
            for (auto section : sections) {
              WordPageNumber number;
              number.section_number = section + 1;
              number.section_pages = section_page_counts_[section];
              auto next = PageFieldText(run, number, FieldPageCount(), references_);
              if (value && next != value) { value.reset(); break; }
              value = std::move(next);
            }
            if (!value || *value != run.text)
              changes.section_page_results[part][{block.source_index, run.origin}] = std::move(value);
          }
        }
      }
      for (size_t i : field_blocks_) {
        size_t offset = 0;
        for (const auto& run : document_->blocks[i].runs) {
          if (!run.field_code.empty() && (!changes.empty() || run.toc_page) &&
              (document_->reliable_page_fields || (document_->updated_contents && run.toc_page) || run.sequence_result || run.text_reference)) {
            auto value = PageFieldText(run, FieldNumber(i, offset), FieldPageCount(), references_);
            if (value != run.text) fields.emplace(std::make_pair(document_->blocks[i].source_index, run.origin), std::move(value));
          }
          offset += run.text.size();
        }
      }
    }
    auto selections = changes.sheet_selections;
    auto tabs = changes.workbook_tabs;
    saving_ = busy_ = true;
    UpdateControls();
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
        base::BindOnce(&OfficeDocument::Write, document_->snapshot, document_->path, destination,
                       document_->digest, std::move(changes), std::move(fields)),
        base::BindOnce(&EditorView::Saved, weak_.GetWeakPtr(), destination, revision, generation, tabs, std::move(selections)));
  }

  void Saved(base::FilePath destination, uint64_t revision, uint64_t generation,
             std::optional<DocumentEdits::WorkbookTabs> tabs, std::map<size_t, CellAddress> selections, SaveResult result) {
    saving_ = busy_ = false;
    save_destination_.clear();
    const bool save_again = std::exchange(save_again_, false);
    if (result.digest.empty()) {
      Message(result.conflict ? IDS_CROFFICE_CONFLICT : IDS_CROFFICE_SAVE_ERROR);
      return;
    }
    path_ = destination;
    saved_workbook_tabs_ = tabs;
    for (auto* states : {&contents_undo_, &contents_redo_})
      for (auto& state : *states) state.document->MarkSaved(destination, result.digest, UINT64_MAX, 0);
    document_->MarkSaved(std::move(destination), std::move(result.digest), revision, generation);
    for (const auto& [sheet, address] : selections)
      if (sheet < document_->worksheet_styles.size()) document_->worksheet_styles[sheet].saved_single_selection = address;
    if (save_again && (document_->dirty() || document_->HasUnsavedSheetSelection() || ChangedWorkbookTabs() != saved_workbook_tabs_) && !close_pending_) {
      Write(document_->path);
      return;
    }
    Message(0);
    if (close_pending_) host_->ResumeClose();
  }

  bool CanClose() override {
    if (!FinishComposition()) return false;
    if (busy_ || picker_) {
      close_pending_ = true;
      return false;
    }
    if (!document_ || !document_->dirty() || discard_revision_ == document_->revision())
      return true;
    close_pending_ = true;
    Message(IDS_CROFFICE_UNSAVED);
    return false;
  }
  void Discard() {
    if (document_) discard_revision_ = document_->revision();
    host_->ResumeClose();
  }
  void ResetClose() override {
    discard_revision_.reset();
    if (std::exchange(close_pending_, false)) Message(0);
  }
  void CancelPending() { host_->CancelClose(); }

  raw_ref<EditorHost> host_;
  ui::ImageModel icon_;
  base::FilePath path_;
  base::FilePath save_destination_;
  bool close_pending_ = false;
  std::optional<uint64_t> discard_revision_;
  std::optional<CellDraft> draft_;
  std::map<size_t, CellDraft> length_drafts_;
  bool confirm_cell_ = false;
  raw_ptr<views::MdTextButton> keep_value_, revert_value_;
  bool resume_focus_ = false;
  gfx::SelectionModel selection_;
  gfx::PointF saved_offset_;
  double manual_scale_ = 1.0;
  raw_ptr<WorksheetGrid> grid_ = nullptr;
  raw_ptr<ScaledSheet> scaled_sheet_ = nullptr;
  base::OneShotTimer reflow_timer_;
  base::OneShotTimer pagination_timer_;
  std::optional<Cursor> pending_style_cursor_;
  std::unique_ptr<WordPagination> opening_layout_;
  bool reflow_pending_ = false;
  std::vector<ContentsHistory> contents_undo_, contents_redo_;
  std::unique_ptr<OfficeDocument> document_;
  std::unique_ptr<PictureLoader> pictures_;
  std::vector<BlockPage> pages_;
  Sheets live_pages_;
  double view_scale_ = 1.0;
  base::CallbackListSubscription scroll_subscription_;
  bool viewport_pending_ = false;
  bool installing_viewport_ = false;
  bool viewport_in_flight_ = false;
  uint64_t opening_generation_ = 0;
  std::optional<OpeningViewport> wanted_viewport_;
  std::vector<WordMetrics> metrics_;
  std::map<std::tuple<size_t, std::string, bool, bool>, int> static_story_heights_;
  std::vector<size_t> field_blocks_;
  std::vector<std::vector<std::pair<size_t, size_t>>> locations_;
  bool note_labels_changed_ = false;
  std::map<std::string, WordBookmarkReference> references_;
  std::set<std::string> text_references_;
  std::vector<size_t> section_page_counts_;
  std::map<size_t, raw_ptr<views::View>> slide_markers_;
  std::unique_ptr<views::Widget> playback_window_;
  views::ViewTracker playback_surface_;
  base::OneShotTimer slide_advance_timer_;
  std::vector<size_t> playback_order_;
  size_t playback_index_ = 0, playback_page_ = 0;
  std::optional<size_t> playback_previous_;
  int playback_step_ = 0;
  std::map<int, SlideFrame> slide_frames_;
  std::optional<int> selected_shape_;
  raw_ptr<views::MenuButton> shape_palette_;
  std::map<size_t, raw_ptr<SlideParagraphView>> slide_hosts_;
  std::map<std::tuple<size_t, size_t, size_t>, raw_ptr<ParagraphField>> fragments_;
  std::map<std::pair<size_t, size_t>, raw_ptr<ParagraphField>> fields_;
  base::ScopedObservation<views::FocusManager, views::FocusChangeListener> focus_observation_{this};
  bool reveal_opening_cell_ = false;
  size_t active_page_ = 0;
  std::optional<size_t> active_;
  TypingStyle typing_;
  std::optional<size_t> shown_slide_, previous_slide_;
  size_t page_ = 0;
  bool busy_ = false;
  bool saving_ = false;
  bool save_again_ = false;
  bool updating_ = false;
  uint64_t ai_request_ = 0;
  uint64_t script_epoch_ = 0;
  bool script_running_ = false;
  std::optional<ScriptRequest> script_picker_;
  bool choosing_save_ = false;
  scoped_refptr<ui::SelectFileDialog> picker_;
  ui::SelectFileDialog::FileTypeInfo types_;
  bool tools_visible_ = true;
  bool show_pane_ = false;
  bool use_opening_zoom_ = true, align_opening_text_ = false;
  bool fit_width_ = true;
  bool fit_slide_ = false;
  std::optional<DocumentEdits::WorkbookTabs> saved_workbook_tabs_;
  std::optional<size_t> selected_sheet_tab_;
  size_t comment_epoch_ = 0;
  std::optional<std::pair<Bookmark, Bookmark>> selected_comment_;
  std::optional<size_t> pending_first_tab_;
  bool reveal_sheet_tab_ = false;
  raw_ptr<views::ScrollView> sheet_tab_scroll_;
  raw_ptr<views::View> sheet_tabs_;
  raw_ptr<AddWorksheetButton> add_sheet_;
  raw_ptr<NavigationPane> pane_;
  raw_ptr<SlideNavigationPane> slide_pane_;
  raw_ptr<SlidePaneDivider> slide_divider_;
  raw_ptr<views::View> context_, workspace_, start_, sheets_, footer_, notice_;
  raw_ptr<views::Label> state_;
  raw_ptr<views::ToggleImageButton> fit_slide_button_;
  raw_ptr<views::Slider> slider_;
  raw_ptr<views::ImageButton> minus_, plus_;
  raw_ptr<views::MdTextButton> zoom_, save_notice_, ai_button_;
  std::vector<raw_ptr<WorksheetTabButton>> sheet_buttons_;
  raw_ptr<views::Label> position_, status_, cell_prompt_;
  raw_ptr<views::MdTextButton> new_, open_;
  raw_ptr<views::ScrollView> writer_scroll_;
  raw_ptr<WriterToolbar> writer_tools_;
  raw_ptr<SheetToolbar> sheet_tools_;
  raw_ptr<views::ImageButton> previous_, next_, navigator_;
  raw_ptr<views::MdTextButton> discard_, cancel_;
  raw_ptr<views::ScrollView> scroll_;
  base::WeakPtrFactory<EditorView> weak_{this};
};
BEGIN_METADATA(EditorView)
END_METADATA
}  // namespace

std::unique_ptr<OfficeEditor> CreateOfficeEditor(EditorHost& host) {
  return std::make_unique<EditorView>(host);
}
}  // namespace croffice
