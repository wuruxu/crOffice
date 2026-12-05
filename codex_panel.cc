#include "crOffice/codex_panel.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

#include "base/functional/bind.h"
#include "base/i18n/rtl.h"
#include "base/i18n/case_conversion.h"
#include "base/memory/raw_ref.h"
#include "base/strings/string_util.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/utf_string_conversions.h"
#include "base/numerics/safe_conversions.h"
#include "cc/paint/paint_flags.h"
#include "cc/paint/paint_shader.h"
#include "components/vector_icons/vector_icons.h"
#include "crOffice/codex_client.h"
#include "crOffice/grit/croffice_strings.h"
#include "crOffice/office_settings.h"
#include "libcr/overlay_scroll_bar.h"
#include "ui/base/clipboard/scoped_clipboard_writer.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/color/color_id.h"
#include "ui/color/color_provider.h"
#include "ui/compositor/layer.h"
#include "ui/events/event.h"
#include "ui/gfx/animation/slide_animation.h"
#include "ui/gfx/animation/throb_animation.h"
#include "ui/gfx/canvas.h"
#include "ui/gfx/color_palette.h"
#include "ui/gfx/color_utils.h"
#include "ui/gfx/geometry/transform_util.h"
#include "ui/gfx/paint_vector_icon.h"
#include "ui/gfx/scoped_canvas.h"
#include "ui/gfx/text_utils.h"
#include "ui/native_theme/native_theme.h"
#include "ui/strings/grit/ui_strings.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/animation/animation_builder.h"
#include "ui/views/background.h"
#include "ui/views/border.h"
#include "ui/views/controls/button/image_button_factory.h"
#include "ui/views/controls/highlight_path_generator.h"
#include "ui/views/controls/label.h"
#include "ui/views/controls/link.h"
#include "ui/views/controls/button/label_button.h"
#include "ui/views/controls/textfield/textfield_controller.h"
#include "ui/views/controls/resize_area.h"
#include "ui/views/controls/scroll_view.h"
#include "ui/views/controls/textarea/textarea.h"
#include "ui/views/layout/box_layout.h"
#include "ui/views/layout/flex_layout.h"
#include "ui/views/view_class_properties.h"
#include "ui/views/vector_icons.h"

namespace croffice {
namespace {
using l10n_util::GetStringUTF16;
using Orientation = views::BoxLayout::Orientation;

constexpr int kComposerRadius = 16;

std::unique_ptr<views::Border> ComposerBorder(bool focused) {
  return views::CreateRoundedRectBorder(1, kComposerRadius,
      focused ? ui::kColorSysStateFocusRing : ui::kColorSysOutline);
}

class MentionRow : public views::LabelButton {
  METADATA_HEADER(MentionRow, views::LabelButton)
 public:
  MentionRow(PressedCallback choose, const std::u16string& name, base::RepeatingClosure hover)
      : LabelButton(std::move(choose), name), hover_(std::move(hover)) {}
  ~MentionRow() override;
 private:
  void OnMouseEntered(const ui::MouseEvent& event) override {
    LabelButton::OnMouseEntered(event);
    hover_.Run();
  }
  base::RepeatingClosure hover_;
};
MentionRow::~MentionRow() = default;
BEGIN_METADATA(MentionRow)
END_METADATA

class ComposerResizeArea : public views::ResizeArea, public views::ResizeAreaDelegate {
  METADATA_HEADER(ComposerResizeArea, views::ResizeArea)
 public:
  ComposerResizeArea(base::RepeatingCallback<void(int, bool)> resize, base::RepeatingClosure reset)
      : ResizeArea(this), resize_(std::move(resize)), reset_(std::move(reset)) {
    set_axis(Axis::kVertical);
    SetPreferredSize(gfx::Size(0, 8));
    const auto name = GetStringUTF16(IDS_CROFFICE_CODEX_RESIZE_INPUT);
    SetTooltipText(name);
    GetViewAccessibility().SetName(name);
  }

 private:
  bool OnMousePressed(const ui::MouseEvent& event) override {
    if (!ResizeArea::OnMousePressed(event)) return false;
    if (event.GetClickCount() == 2) reset_.Run();
    return true;
  }
  void OnResize(int amount, bool done) override {
    if (done && !last_amount_) return;
    last_amount_ = done ? std::nullopt : std::optional(amount);
    resize_.Run(amount, done);
    SchedulePaint();
  }
  void OnMouseCaptureLost() override {
    // Commit the last real pointer position before ResizeArea clears its drag.
    if (last_amount_) OnResize(*last_amount_, true);
    ResizeArea::OnMouseCaptureLost();
  }
  void OnMouseEntered(const ui::MouseEvent&) override { SchedulePaint(); }
  void OnMouseExited(const ui::MouseEvent&) override { SchedulePaint(); }
  void OnPaintBackground(gfx::Canvas* canvas) override {
    const int grip_width = std::min(width(), 30);
    const auto color = IsMouseHovered() || is_resizing() ? ui::kColorSysPrimary : ui::kColorSysOutline;
    cc::PaintFlags paint;
    paint.setAntiAlias(true);
    paint.setColor(GetColorProvider()->GetColor(color));
    canvas->DrawRoundRect(gfx::Rect((width() - grip_width) / 2, (height() - 2) / 2, grip_width, 2), 1, paint);
  }
  base::RepeatingCallback<void(int, bool)> resize_;
  base::RepeatingClosure reset_;
  std::optional<int> last_amount_;
};
BEGIN_METADATA(ComposerResizeArea)
END_METADATA

class CommandInput : public views::Textarea, public views::TextfieldController {
  METADATA_HEADER(CommandInput, views::Textarea)
 public:
  CommandInput(views::View& composer, base::RepeatingClosure send, base::RepeatingClosure changed, base::RepeatingClosure blur,
               base::RepeatingCallback<bool(const ui::KeyEvent&)> mention_key)
      : composer_(composer), send_(std::move(send)), changed_(std::move(changed)), blur_(std::move(blur)), mention_key_(std::move(mention_key)) {
    SetController(this);
    // The panel can receive its first theme while closed and disabled. Resolve
    // the editor's colors independently of that transient ancestor state.
    SetTextColorId(ui::kColorTextfieldForeground);
    SetDisabledTextColorId(ui::kColorTextfieldForegroundDisabled);
    SetBackgroundEnabled(false);
    SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(2, 4)));
    RemoveHoverEffect();
  }
  ~CommandInput() override { SetController(nullptr); }
 private:
  bool SkipDefaultKeyEventProcessing(const ui::KeyEvent& event) override {
    // Keep typing history shortcuts local even when the composer has nothing to undo.
    const auto command = GetCommandForKeyEvent(event);
    return command == ui::TextEditCommand::UNDO || command == ui::TextEditCommand::REDO ||
           Textarea::SkipDefaultKeyEventProcessing(event);
  }

  void OnFocus() override {
    Textarea::OnFocus();
    composer_->SetBorder(ComposerBorder(true));
    changed_.Run();
  }

  void OnBlur() override {
    Textarea::OnBlur();
    if (parent()) composer_->SetBorder(ComposerBorder(false));
    blur_.Run();
  }

  bool PreHandleKeyPressed(const ui::KeyEvent& event) override {
    if (IsIMEComposing()) return event.key_code() == ui::VKEY_RETURN || Textarea::PreHandleKeyPressed(event);
    if (mention_key_.Run(event)) return true;
    if (event.key_code() == ui::VKEY_RETURN && !event.IsShiftDown()) {
      if (!event.is_repeat()) send_.Run();
      return true;
    }
    return Textarea::PreHandleKeyPressed(event);
  }
  void OnAfterUserAction(views::Textfield*) override { changed_.Run(); }
  const raw_ref<views::View> composer_;
  base::RepeatingClosure send_, changed_, blur_;
  base::RepeatingCallback<bool(const ui::KeyEvent&)> mention_key_;
};
BEGIN_METADATA(CommandInput)
END_METADATA

class ChatActionButton : public views::ImageButton {
  METADATA_HEADER(ChatActionButton, views::ImageButton)
 public:
  ChatActionButton(const gfx::VectorIcon& icon, int label, PressedCallback callback,
                   views::IconColors colors = {ui::kColorIcon, ui::kColorIconDisabled})
      : ImageButton(std::move(callback)) {
    const auto name = gfx::RemoveAccelerator(GetStringUTF16(label));
    SetTooltipText(name);
    GetViewAccessibility().SetName(name);
    SetRequestFocusOnPress(false);
    SetPreferredSize(gfx::Size(32, 32));
    SetImageHorizontalAlignment(ALIGN_CENTER);
    SetImageVerticalAlignment(ALIGN_MIDDLE);
    views::SetImageFromVectorIconWithColor(this, icon, 18, colors);
    views::InstallPillHighlightPathGenerator(this);
    SetAnimateOnStateChange(true);
    SetAnimationDuration(base::Milliseconds(120));
    press_.SetSlideDuration(base::Milliseconds(100));
  }

 private:
  void StateChanged(ButtonState old_state) override {
    ImageButton::StateChanged(old_state);
    if (gfx::Animation::PrefersReducedMotion()) press_.Reset();
    else if (GetState() == STATE_PRESSED) press_.Reset(1);
    else if (old_state == STATE_PRESSED) press_.Hide();
  }

  void PaintButtonContents(gfx::Canvas* canvas) override {
    const bool reduced = gfx::Animation::PrefersReducedMotion();
    const bool pressed = GetState() == STATE_PRESSED;
    const double hover = reduced ? double(GetState() == STATE_HOVERED) : hover_animation().GetCurrentValue();
    if (GetState() != STATE_DISABLED && (pressed || hover > 0)) {
      const auto color = GetColorProvider()->GetColor(pressed ? ui::kColorSysStatePressed : ui::kColorSysStateHoverOnSubtle);
      cc::PaintFlags paint;
      paint.setAntiAlias(true);
      paint.setColor(SkColorSetA(color, base::ClampRound(SkColorGetA(color) * (pressed ? 1.0 : hover))));
      canvas->DrawRoundRect(GetLocalBounds(), height() / 2, paint);
    }
    gfx::ScopedCanvas scoped(canvas);
    if (!reduced && press_.GetCurrentValue() > 0) {
      const float scale = 1.f - 0.08f * press_.GetCurrentValue();
      canvas->Transform(gfx::GetScaleTransform(GetLocalBounds().CenterPoint(), scale));
    }
    ImageButton::PaintButtonContents(canvas);
  }

  gfx::SlideAnimation press_{this};
};
BEGIN_METADATA(ChatActionButton)
END_METADATA

struct ReplyStyle {
  ui::ColorId color;
  const gfx::VectorIcon& icon;
};

ReplyStyle StyleForReply(CodexReplyState state) {
  switch (state) {
    case CodexReplyState::kInterpreting: return {ui::kColorAccent, views::kMoreHorizIcon};
    case CodexReplyState::kApplying: return {ui::kColorCssSystemVisitedText, vector_icons::kEditIcon};
    case CodexReplyState::kSuccess: return {ui::kColorAlertLowSeverity, views::kCheckIcon};
    case CodexReplyState::kNeutral: return {ui::kColorSysOnSurfaceSecondary, vector_icons::kInfoIcon};
    case CodexReplyState::kNeedsDetail: return {ui::kColorAlertMediumSeverityIcon, vector_icons::kHelpIcon};
    case CodexReplyState::kError: return {ui::kColorAlertHighSeverity, vector_icons::kErrorIcon};
  }
}
}  // namespace

class CodexModelBadge : public views::View {
  METADATA_HEADER(CodexModelBadge, views::View)
 public:
  CodexModelBadge() {
    auto* row = SetLayoutManager(std::make_unique<views::BoxLayout>(
        Orientation::kHorizontal, gfx::Insets::VH(2, 7), 3));
    model_ = AddChildView(std::make_unique<views::Label>());
    model_->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
    model_->SetElideBehavior(gfx::ELIDE_TAIL);
    row->SetFlexForView(model_, 1);
    separator_ = AddChildView(std::make_unique<views::Label>(u"·"));
    separator_->GetViewAccessibility().SetIsIgnored(true);
    effort_ = AddChildView(std::make_unique<views::Label>());
    for (auto* label : {model_.get(), separator_.get(), effort_.get()}) {
      label->SetFontList(label->font_list().DeriveWithSizeDelta(-1));
      label->SetHandlesTooltips(false);
      label->SetAutoColorReadabilityEnabled(false);
      label->SetSubpixelRenderingEnabled(false);
    }
  }

  void SetOptions(const OfficeCodexOptions& options) {
    const auto fallback = GetStringUTF16(IDS_CROFFICE_CODEX_DEFAULT);
    const auto model = options.model.empty() ? fallback : base::UTF8ToUTF16(options.model);
    const auto effort = options.effort.empty() ? fallback : OfficeCodexEffortLabel(options.effort);
    model_->SetText(model);
    effort_->SetText(effort);
    SetTooltipText(GetStringUTF16(IDS_CROFFICE_CODEX_MODEL) + u"  " + model + u"\n" +
                   GetStringUTF16(IDS_CROFFICE_CODEX_EFFORT) + u"  " + effort);
  }

 private:
  void OnThemeChanged() override {
    views::View::OnThemeChanged();
    const auto* colors = GetColorProvider();
    if (GetNativeTheme()->forced_colors() != ui::ColorProviderKey::ForcedColors::kNone) {
      top_ = bottom_ = highlight_ = shade_ = colors->GetColor(ui::kColorCssSystemWindow);
      for (auto* label : {model_.get(), separator_.get(), effort_.get()})
        label->SetEnabledColor(ui::kColorCssSystemWindowText);
    } else {
      const SkColor surface = colors->GetColor(ui::kColorSysSurface4);
      const bool dark = color_utils::IsDark(surface);
      top_ = color_utils::AlphaBlend(SK_ColorWHITE, surface, dark ? 0.06f : 0.24f);
      bottom_ = color_utils::AlphaBlend(SK_ColorBLACK, surface, dark ? 0.06f : 0.03f);
      highlight_ = color_utils::AlphaBlend(SK_ColorWHITE, top_, dark ? 0.20f : 0.65f);
      shade_ = color_utils::AlphaBlend(SK_ColorBLACK, bottom_, dark ? 0.28f : 0.16f);
      // Use the less contrasting end of the gradient underneath the text.
      const SkColor background = dark ? top_ : bottom_;
      model_->SetEnabledColor(color_utils::BlendForMinContrast(colors->GetColor(ui::kColorSysPrimary), background).color);
      effort_->SetEnabledColor(color_utils::BlendForMinContrast(
          dark ? gfx::kGooglePurple200 : gfx::kGooglePurple700, background).color);
      separator_->SetEnabledColor(color_utils::BlendForMinContrast(
          colors->GetColor(ui::kColorSysOnSurfaceSubtle), background).color);
    }
    SchedulePaint();
  }

  void OnPaintBackground(gfx::Canvas* canvas) override {
    if (size().IsEmpty()) return;
    const float h = height();
    const float edge = std::min(0.5f, 1.f / h);
    const SkPoint axis[] = {{0, 0}, {0, h}};
    const SkColor4f stops[] = {SkColor4f::FromColor(highlight_), SkColor4f::FromColor(top_),
                               SkColor4f::FromColor(bottom_), SkColor4f::FromColor(shade_)};
    const float positions[] = {0, edge, 1 - edge, 1};
    cc::PaintFlags paint;
    paint.setAntiAlias(true);
    paint.setShader(cc::PaintShader::MakeLinearGradient(axis, stops, positions, 4, SkTileMode::kClamp));
    canvas->DrawRoundRect(gfx::RectF(GetLocalBounds()), h / 2, paint);
  }

  raw_ptr<views::Label> model_, separator_, effort_;
  SkColor highlight_ = SK_ColorTRANSPARENT, top_ = SK_ColorTRANSPARENT;
  SkColor bottom_ = SK_ColorTRANSPARENT, shade_ = SK_ColorTRANSPARENT;
};
BEGIN_METADATA(CodexModelBadge)
END_METADATA

class CodexReplyLabel : public views::Label, public gfx::AnimationDelegate {
  METADATA_HEADER(CodexReplyLabel, views::Label)
 public:
  explicit CodexReplyLabel(std::u16string_view text) : Label(text) {
    SetBorder(views::CreateEmptyBorder(base::i18n::IsRTL() ? gfx::Insets::TLBR(8, 12, 8, 36) :
                                                            gfx::Insets::TLBR(8, 36, 8, 12)));
    animation_.SetThrobDuration(base::Milliseconds(700));
    animation_.SetSlideDuration(base::Milliseconds(150));
  }

  void SetState(CodexReplyState state) {
    if (state == state_) return;
    const bool animate = IsDrawn() && !gfx::Animation::PrefersReducedMotion();
    if (animate) from_color_ = StripeColor();
    state_ = state;
    animation_.Reset(animate ? 0 : 1);
    if (animate) animation_.Show();
    SchedulePaint();
  }

 private:
  SkColor StripeColor() const {
    const SkColor color = GetColorProvider()->GetColor(StyleForReply(state_).color);
    if (state_ == CodexReplyState::kInterpreting || !animation_.is_animating()) return color;
    return gfx::Tween::ColorValueBetween(animation_.GetCurrentValue(), from_color_, color);
  }

  void UpdateMotion() {
    if (!IsDrawn() || gfx::Animation::PrefersReducedMotion()) animation_.Reset(1);
    else if (state_ == CodexReplyState::kInterpreting) animation_.StartThrobbing(-1);
  }
  void AddedToWidget() override {
    Label::AddedToWidget();
    UpdateMotion();
  }
  void VisibilityChanged(views::View* starting_from, bool is_visible) override {
    Label::VisibilityChanged(starting_from, is_visible);
    UpdateMotion();
  }
  void AnimationProgressed(const gfx::Animation*) override { SchedulePaint(); }

  void OnPaint(gfx::Canvas* canvas) override {
    Label::OnPaint(canvas);
    constexpr int size = 16;
    const auto style = StyleForReply(state_);
    cc::PaintFlags paint;
    paint.setAntiAlias(true);
    paint.setColor(StripeColor());
    canvas->DrawRoundRect(gfx::RectF(GetMirroredXWithWidthInView(3, 3), 6, 3, std::max(0, height() - 12)), 1.5f, paint);
    const int x = GetMirroredXWithWidthInView(13, size);
    const int y = GetInsets().top() + (font_list().GetHeight() - size) / 2;
    const SkColor color = GetColorProvider()->GetColor(style.color);
    if (state_ == CodexReplyState::kInterpreting && animation_.is_animating() && !gfx::Animation::PrefersReducedMotion()) {
      paint.setColor(color);
      const float phase = 4.f * animation_.GetCurrentValue();
      for (int dot = 0; dot < 3; ++dot) {
        const float lift = 2.f * std::max(0.f, 1.f - std::abs(phase - (dot + 1)));
        canvas->DrawCircle(gfx::PointF(x + 3 + dot * 5, y + 8 - lift), 1.6f, paint);
      }
    } else {
      canvas->DrawImageInt(gfx::CreateVectorIcon(style.icon, size, color), x, y);
    }
  }

  CodexReplyState state_ = CodexReplyState::kInterpreting;
  SkColor from_color_ = SK_ColorTRANSPARENT;
  gfx::ThrobAnimation animation_{this};
};
BEGIN_METADATA(CodexReplyLabel)
END_METADATA

CodexPanel::CodexPanel(base::RepeatingClosure send, base::RepeatingClosure fresh, base::RepeatingClosure close, MentionList documents,
                       ObjectList objects, PreviewObject preview)
    : documents_(std::move(documents)), objects_(std::move(objects)), preview_(std::move(preview)) {
  auto* layout = SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kHorizontal));
  auto* grip = AddChildView(std::make_unique<views::ResizeArea>(this));
  grip->SetPreferredSize(gfx::Size(6, 0));
  grip->SetBorder(views::CreateSolidSidedBorder(gfx::Insets::TLBR(0, 1, 0, 0), ui::kColorSysDivider));
  grip->GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_CODEX_EDIT));
  SetBackground(views::CreateSolidBackground(ui::kColorSysSurface));
  auto* pane = AddChildView(std::make_unique<views::View>());
  layout->SetFlexForView(pane, 1);
  auto* stack = pane->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kVertical));
  auto* header = pane->AddChildView(std::make_unique<views::View>());
  header->SetBackground(views::CreateSolidBackground(ui::kColorSysSurface2));
  header->SetBorder(views::CreateSolidSidedBorder(gfx::Insets::TLBR(0, 0, 1, 0), ui::kColorSysDivider));
  auto* bar = header->SetLayoutManager(std::make_unique<views::FlexLayout>());
  bar->SetOrientation(views::LayoutOrientation::kHorizontal)
      .SetCrossAxisAlignment(views::LayoutAlignment::kCenter)
      .SetInteriorMargin(gfx::Insets::VH(0, 10))
      .SetMinimumCrossAxisSize(39);
  auto* title = header->AddChildView(std::make_unique<views::Label>(GetStringUTF16(IDS_CROFFICE_CODEX_TITLE)));
  title->SetFontList(title->font_list().DeriveWithWeight(gfx::Font::Weight::SEMIBOLD));
  model_badge_ = header->AddChildView(std::make_unique<CodexModelBadge>());
  model_badge_->SetProperty(views::kMarginsKey, gfx::Insets::VH(0, 8));
  model_badge_->SetProperty(views::kFlexBehaviorKey, views::FlexSpecification(views::LayoutOrientation::kHorizontal,
      views::MinimumFlexSizeRule::kScaleToZero, views::MaximumFlexSizeRule::kUnbounded)
          .WithAlignment(views::LayoutAlignment::kStart));
  SetModelOptions(GetOfficeCodexOptions());
  model_subscription_ = OnOfficeCodexOptionsChanged(base::BindRepeating(
      &CodexPanel::OnModelPreferencesChanged, weak_.GetWeakPtr()));
  fresh_ = header->AddChildView(std::make_unique<ChatActionButton>(
      vector_icons::kAdd2Icon, IDS_CROFFICE_CODEX_FRESH, std::move(fresh)));
  header->AddChildView(std::make_unique<ChatActionButton>(vector_icons::kCloseIcon, IDS_CROFFICE_CLOSE, std::move(close)));

  auto* body = pane->AddChildView(std::make_unique<views::View>());
  stack->SetFlexForView(body, 1);
  auto* column = body->SetLayoutManager(std::make_unique<views::BoxLayout>(
      Orientation::kVertical, gfx::Insets::TLBR(8, 10, 10, 10), 8));
  scroll_ = body->AddChildView(std::make_unique<views::ScrollView>());
  scroll_->SetPreferredSize(gfx::Size());
  scroll_->ClipHeightTo(0, std::numeric_limits<int>::max());
  scroll_->SetHorizontalScrollBarMode(views::ScrollView::ScrollBarMode::kDisabled);
  scroll_->SetVerticalScrollBar(libcr::OverlayScrollBar::CreateWithExpandingThumb(views::ScrollBar::Orientation::kVertical));
  history_ = scroll_->SetContents(std::make_unique<views::View>());
  history_->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kVertical, gfx::Insets::VH(4, 0), 8));
  scroll_->RegisterPostLayoutCallback(base::BindRepeating([](CodexPanel* pane, views::ScrollView* scroll) {
    if (pane->IsDrawn() && std::exchange(pane->reveal_latest_, false))
      scroll->ScrollToOffset(gfx::PointF(0, scroll->vertical_scroll_bar()->GetMaxPosition()));
  }, base::Unretained(this)));
  column->SetFlexForView(scroll_, 1);

  mention_menu_ = body->AddChildView(std::make_unique<views::ScrollView>());
  mention_menu_->ClipHeightTo(0, 144);
  mention_menu_->SetHorizontalScrollBarMode(views::ScrollView::ScrollBarMode::kDisabled);
  mention_rows_ = mention_menu_->SetContents(std::make_unique<views::View>());
  mention_rows_->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kVertical));
  mention_menu_->SetVisible(false);
  auto* composer = body->AddChildView(std::make_unique<views::View>());
  composer->SetBackground(views::CreateRoundedRectBackground(ui::kColorSysSurface2, kComposerRadius));
  composer->SetBorder(ComposerBorder(false));
  composer->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kVertical));
  composer->AddChildView(std::make_unique<ComposerResizeArea>(
      base::BindRepeating(&CodexPanel::ResizeInput, weak_.GetWeakPtr()),
      base::BindRepeating(&CodexPanel::ResetInputHeight, weak_.GetWeakPtr())));
  auto* controls = composer->AddChildView(std::make_unique<views::View>());
  auto* row = controls->SetLayoutManager(std::make_unique<views::BoxLayout>(
      Orientation::kHorizontal, gfx::Insets::TLBR(0, 8, 8, 8), 4));
  row->set_cross_axis_alignment(views::LayoutAlignment::kEnd);
  input_ = controls->AddChildView(std::make_unique<CommandInput>(*composer, send,
      base::BindRepeating(&CodexPanel::UpdateMentions, weak_.GetWeakPtr()),
      base::BindRepeating(&CodexPanel::HideMentions, weak_.GetWeakPtr()),
      base::BindRepeating(&CodexPanel::MentionKey, base::Unretained(this))));
  ApplyInputHeight(OfficeCodexInputHeight());
  send_ = controls->AddChildView(std::make_unique<ChatActionButton>(vector_icons::kSendIcon, IDS_CROFFICE_CODEX_SEND,
      std::move(send), views::IconColors(ui::kColorSysOnSecondaryContainer, ui::kColorIconDisabled, ui::kColorSysOnSecondaryContainer)));
  send_->SetPreferredSize(gfx::Size(0, 32));
  send_->SetBackground(views::CreateRoundedRectBackground(ui::kColorSysSecondaryContainer, 16));
  row->SetFlexForView(input_, 818);
  row->SetFlexForView(send_, 182);
  SetPreferredSize(gfx::Size(requested_width_, 0));
  SetVisible(false);
}

CodexPanel::~CodexPanel() = default;

int CodexPanel::ApplyInputHeight(int requested) {
  const int maximum = std::max(kDefaultCodexInputHeight, base::ClampFloor(height() * 0.4));
  const int applied = std::clamp(requested, kDefaultCodexInputHeight, maximum);
  input_->SetPreferredSize(gfx::Size(0, applied));
  return applied;
}

void CodexPanel::ResizeInput(int amount, bool done) {
  if (!input_drag_start_) input_drag_start_ = input_->GetPreferredSize({}).height();
  const int applied = ApplyInputHeight(*input_drag_start_ - amount);
  if (done) {
    SetOfficeCodexInputHeight(applied);
    input_drag_start_.reset();
  }
}

void CodexPanel::ResetInputHeight() {
  input_drag_start_.reset();
  SetOfficeCodexInputHeight(ApplyInputHeight(kDefaultCodexInputHeight));
}

void CodexPanel::OnBoundsChanged(const gfx::Rect& previous) {
  views::View::OnBoundsChanged(previous);
  if (input_ && previous.height() != height())
    ApplyInputHeight(input_drag_start_ ? input_->GetPreferredSize({}).height() : OfficeCodexInputHeight());
}

void CodexPanel::VisibilityChanged(views::View* starting_from, bool is_visible) {
  views::View::VisibilityChanged(starting_from, is_visible);
  if (is_visible && input_ && !input_drag_start_) ApplyInputHeight(OfficeCodexInputHeight());
}

void CodexPanel::SetOpen(bool open, bool animate) {
  open_ = open;
  if (open) ResolveHeaderDefaults();
  if (!open) HideMentions();
  SetEnabled(open);
  const auto duration = gfx::Animation::RichAnimationDuration(base::Milliseconds(open ? 180 : 140));
  if (!animate || duration.is_zero() || gfx::Animation::PrefersReducedMotion() ||
      !GetWidget() || !parent()->IsDrawn()) {
    if (layer()) {
      layer()->GetAnimator()->AbortAllAnimations();
      layer()->SetTransform(gfx::Transform());
      layer()->SetOpacity(1.f);
    }
    SetVisible(open);
    return;
  }

  if (!layer()) {
    SetPaintToLayer();
    layer()->SetFillsBoundsOpaquely(false);
  }
  const auto offset = gfx::Transform::MakeTranslation(base::i18n::IsRTL() ? -24 : 24, 0);
  if (!GetVisible()) {
    layer()->SetTransform(offset);
    layer()->SetOpacity(0.f);
    SetVisible(true);
  }
  views::AnimationBuilder animation;
  animation.SetPreemptionStrategy(ui::LayerAnimator::IMMEDIATELY_ANIMATE_TO_NEW_TARGET);
  if (!open) {
    // Keep the panel's layout slot until its layer has finished sliding out.
    animation.OnEnded(base::BindOnce([](base::WeakPtr<CodexPanel> panel) {
      if (panel && !panel->is_open()) panel->SetVisible(false);
    }, weak_.GetWeakPtr()));
  }
  const auto easing = open ? gfx::Tween::EASE_OUT : gfx::Tween::EASE_IN;
  animation.Once().SetDuration(duration)
      .SetTransform(layer(), open ? gfx::Transform() : offset, easing)
      .SetOpacity(layer(), open ? 1.f : 0.f, easing);
}

void CodexPanel::SetAvailableWidth(int width) {
  available_width_ = width;
  const int maximum = std::max(1, width / 2);
  SetPreferredSize(gfx::Size(std::clamp(requested_width_, std::min(250, maximum), maximum), 0));
}

std::optional<base::UnguessableToken> CodexPanel::MentionId() {
  UpdateMentions();
  if (!mentions_[0].bound) return {};
  return std::get<base::UnguessableToken>(mentions_[0].bound->target);
}

std::vector<CodexPanel::ObjectTarget> CodexPanel::MentionedObjects() const {
  std::vector<const Mention*> ordered;
  for (const auto& slot : mentions_) {
    if (slot.bound && std::holds_alternative<ObjectTarget>(slot.bound->target)) ordered.push_back(&*slot.bound);
  }
  std::ranges::sort(ordered, {}, &Mention::start);
  std::vector<ObjectTarget> targets;
  for (const auto* mention : ordered) targets.push_back(std::get<ObjectTarget>(mention->target));
  return targets;
}

void CodexPanel::RefreshObjectCandidates() {
  object_choices_.reset();
  if (mention_menu_->GetVisible() && query_slot_ == 1) UpdateMentions();
}

void CodexPanel::TrackMentionEdits(const std::u16string& text) {
  if (text == previous_input_) return;
  size_t left = 0, right = 0;
  const size_t common = std::min(text.size(), previous_input_.size());
  while (left < common && text[left] == previous_input_[left]) ++left;
  while (right < common - left && text[text.size()-1-right] == previous_input_[previous_input_.size()-1-right]) ++right;
  for (auto& slot : mentions_) {
    if (auto& bound = slot.bound) {
      if (previous_input_.size() - right <= bound->start)
        bound->start = text.size() - (previous_input_.size() - bound->start);
      else if (left < bound->start + bound->token.size()) {
        slot.detached = std::exchange(bound, std::nullopt);
        slot.detached_input = previous_input_;
      }
    }
    if (!slot.bound && slot.detached && text == slot.detached_input) {
      slot.bound = std::exchange(slot.detached, std::nullopt);
      slot.detached_input.clear();
    }
  }
  previous_input_ = text;
}

void CodexPanel::UpdateMentions() {
  if (choosing_mention_ || !input_) return;
  const std::u16string text(input_->GetText());
  TrackMentionEdits(text);
  const size_t caret = input_->GetCursorPosition();
  if (dismissed_ && (dismissed_->first != text || dismissed_->second != caret)) dismissed_.reset();
  const auto at = caret ? text.find_last_of(u"@#", caret - 1) : text.npos;
  if (dismissed_ || at == text.npos || input_->IsIMEComposing() || !input_->GetSelectedRange().is_empty() ||
      !input_->HasFocus() || pending() || (at && (base::IsAsciiAlphaNumeric(text[at-1]) || text[at-1] == u'_')) ||
      text.find(u'\n', at) < caret) {
    HideMentions();
    return;
  }
  query_slot_ = text[at] == u'#' ? 1 : 0;
  for (const auto& slot : mentions_) {
    if (slot.bound && at >= slot.bound->start && at < slot.bound->start + slot.bound->token.size()) {
      HideMentions();
      return;
    }
  }
  const auto query = base::i18n::FoldCase(std::u16string_view(text).substr(at + 1, caret - at - 1));
  const auto word = std::u16string_view(query).substr(0, query.find_first_of(u" \t,;，。；"));
  if ((!query_slot_ && mentions_.front().bound) || (query_slot_ && (word.size() == 3 || word.size() == 4 ||
      word.size() == 6 || word.size() == 8) && std::ranges::all_of(word, [](char16_t c) { return base::IsHexDigit(c); }))) {
    HideMentions();
    return;
  }
  std::vector<Candidate> choices;
  if (query_slot_) {
    if (!object_choices_) object_choices_ = objects_.Run();
    if (!object_choices_) { HideMentions(); return; }
    choices = *object_choices_;
  } else {
    for (auto& doc : documents_.Run())
      choices.push_back({doc.id, std::move(doc.name), std::move(doc.directory), std::move(doc.icon)});
  }
  std::map<std::u16string, size_t> counts;
  for (const auto& item : choices) ++counts[item.name];
  candidates_.clear();
  highlighted_.reset();
  mention_rows_->RemoveAllChildViews();
  query_start_ = at;
  selected_mention_ = 0;
  for (auto& item : choices) {
    if (!base::i18n::FoldCase(item.name).contains(query) && !(query_slot_ && base::i18n::FoldCase(item.detail).contains(query))) continue;
    auto name = item.name;
    if (counts[name] > 1) {
      name += u" — " + (item.detail.empty() ? base::NumberToString16(&item - choices.data() + 1) : item.detail);
      if (const auto* target = std::get_if<ObjectTarget>(&item.target))
        name += u" · " + (target->object.key.empty() ? base::NumberToString16(target->object.index) :
                                                        base::UTF8ToUTF16(target->object.key));
    }
    auto* button = mention_rows_->AddChildView(std::make_unique<MentionRow>(
        base::BindRepeating(&CodexPanel::ChooseMention, weak_.GetWeakPtr(), candidates_.size()), name,
        base::BindRepeating([](CodexPanel* panel, size_t index) {
          if (index >= panel->candidates_.size()) return;
          panel->selected_mention_ = index;
          panel->HighlightMention();
        }, base::Unretained(this), candidates_.size())));
    button->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
    button->SetImageModel(views::Button::STATE_NORMAL, item.icon);
    button->SetRequestFocusOnPress(false);
    button->SetFocusBehavior(views::View::FocusBehavior::NEVER);
    button->SetTooltipText(name);
    if (query_slot_) {
      item.name = std::move(name);
      std::get<ObjectTarget>(item.target).label = item.name;
    }
    candidates_.push_back(std::move(item));
  }
  if (candidates_.empty()) mention_rows_->AddChildView(std::make_unique<views::Label>(
      GetStringUTF16(query_slot_ ? IDS_CROFFICE_OBJECT_MENTION_EMPTY : IDS_CROFFICE_MENTION_EMPTY)));
  mention_menu_->SetVisible(true);
  HighlightMention();
}

void CodexPanel::HideMentions() {
  object_choices_.reset();
  mention_menu_->SetVisible(false);
  preview_.Run(std::nullopt);
}

void CodexPanel::HighlightMention() {
  if (highlighted_ && *highlighted_ == selected_mention_) return;
  if (highlighted_) mention_rows_->children()[*highlighted_]->SetBackground(nullptr);
  highlighted_.reset();
  std::optional<ObjectTarget> preview;
  if (selected_mention_ < candidates_.size()) {
    auto* row = mention_rows_->children()[selected_mention_].get();
    row->SetBackground(views::CreateRoundedRectBackground(ui::kColorSysSecondaryContainer, 4));
    row->ScrollViewToVisible();
    highlighted_ = selected_mention_;
    if (auto* object = std::get_if<ObjectTarget>(&candidates_[selected_mention_].target)) preview = *object;
  }
  preview_.Run(preview);
}

bool CodexPanel::MentionKey(const ui::KeyEvent& event) {
  if (!mention_menu_->GetVisible()) return false;
  if (event.key_code() == ui::VKEY_ESCAPE) {
    dismissed_.emplace(input_->GetText(), input_->GetCursorPosition());
    HideMentions();
    return true;
  }
  if (event.IsShiftDown() || event.IsControlDown() || event.IsAltDown()) return false;
  if (event.key_code() == ui::VKEY_RETURN) {
    if (query_slot_ && candidates_.empty()) return false;
    if (!event.is_repeat() && !candidates_.empty()) ChooseMention(selected_mention_);
    return true;
  }
  if (candidates_.empty()) return false;
  if (event.key_code() == ui::VKEY_UP)
    selected_mention_ = (selected_mention_ + candidates_.size() - 1) % candidates_.size();
  else if (event.key_code() == ui::VKEY_DOWN)
    selected_mention_ = (selected_mention_ + 1) % candidates_.size();
  else return false;
  HighlightMention();
  return true;
}

void CodexPanel::ChooseMention(size_t index) {
  if (index >= candidates_.size() || !mention_menu_->GetVisible()) return;
  choosing_mention_ = true;
  const auto& item = candidates_[index];
  Mention binding{item.target, query_start_, (query_slot_ ? u"#" : u"@") + item.name};
  input_->SetSelectedRange(gfx::Range(query_start_, input_->GetCursorPosition()));
  input_->InsertOrReplaceText(binding.token + u" ");
  TrackMentionEdits(std::u16string(input_->GetText()));
  Slot slot{std::move(binding), {}, {}};
  if (query_slot_) mentions_.push_back(std::move(slot));
  else mentions_.front() = std::move(slot);
  HideMentions();
  input_->RequestFocus();
  choosing_mention_ = false;
}

void CodexPanel::OnResize(int amount, bool done) {
  if (!drag_width_) drag_width_ = width();
  const int maximum = std::max(1, available_width_ / 2);
  requested_width_ = std::clamp(*drag_width_ - amount, std::min(250, maximum), maximum);
  SetAvailableWidth(available_width_);
  if (done) drag_width_.reset();
}

bool CodexPanel::CanSend() const { return send_->GetEnabled() && !pending(); }

void CodexPanel::SetModelOptions(OfficeCodexOptions options) {
  // A turn acknowledgement or a settings change supersedes an earlier lookup.
  model_lookup_.InvalidateWeakPtrs();
  needs_model_defaults_ = options.model.empty() || options.effort.empty();
  model_badge_->SetOptions(options);
}

void CodexPanel::ResolveHeaderDefaults() {
  if (!open_ || pending() || !needs_model_defaults_ || model_lookup_.HasWeakPtrs()) return;
  CodexClient::ResolveOptions(GetOfficeCodexOptions(),
      base::BindOnce(&CodexPanel::SetModelOptions, model_lookup_.GetWeakPtr()));
}

void CodexPanel::OnModelPreferencesChanged() {
  refresh_options_after_turn_ = pending();
  if (!pending()) {
    SetModelOptions(GetOfficeCodexOptions());
    ResolveHeaderDefaults();
  }
}

void CodexPanel::SetActionsEnabled(bool ready, bool has_thread) {
  send_->SetEnabled(ready && !pending());
  fresh_->SetEnabled(!pending() && (has_thread || !history_->children().empty()));
}

void CodexPanel::AddMessage(bool user, std::u16string_view text) {
  auto* item = history_->AddChildView(std::make_unique<views::View>());
  auto* row = item->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kHorizontal,
      gfx::Insets::TLBR(0, user ? 32 : 0, 0, user ? 0 : 32)));
  row->set_main_axis_alignment(user ? views::LayoutAlignment::kEnd : views::LayoutAlignment::kStart);
  views::Label* label;
  if (user) {
    label = item->AddChildView(std::make_unique<views::Label>(text));
    label->SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(8, 12)));
  } else {
    response_ = item->AddChildView(std::make_unique<CodexReplyLabel>(text));
    label = response_;
  }
  label->SetMultiLine(true);
  label->SetAllowCharacterBreak(true);
  label->SetSelectable(true);
  label->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
  label->SetBackground(views::CreateRoundedRectBackground(
      user ? ui::kColorSysPrimaryContainer : ui::kColorSysSurface2, 12));
  label->SetEnabledColor(user ? ui::kColorSysOnPrimaryContainer : ui::kColorSysOnSurface);
  reveal_latest_ = true;
}

void CodexPanel::ClearEditReview() {
  if (review_) history_->RemoveChildViewT(std::exchange(review_, nullptr).get());
}

void CodexPanel::SetEditReview(std::u16string_view summary, base::RepeatingClosure show_last) {
  ClearEditReview();
  review_ = history_->AddChildView(std::make_unique<views::View>());
  auto* layout = review_->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kHorizontal, gfx::Insets(), 8));
  layout->set_cross_axis_alignment(views::LayoutAlignment::kCenter);
  layout->set_main_axis_alignment(views::LayoutAlignment::kEnd);
  if (!summary.empty()) {
    auto* label = review_->AddChildView(std::make_unique<views::Label>(summary));
    label->SetSelectable(true);
    label->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
    layout->SetFlexForView(label, 1);
  }
  reveal_latest_ |= scroll_->GetVisibleRect().bottom() >= history_->height() - 1;
  if (!show_last) return;
  auto* link = review_->AddChildView(std::make_unique<views::Link>(GetStringUTF16(IDS_CROFFICE_AI_VIEW_LAST_EDIT)));
  link->SetFocusBehavior(views::View::FocusBehavior::ACCESSIBLE_ONLY);
  link->SetCallback(std::move(show_last));
}

void CodexPanel::Reset() {
  mentions_.assign(1, Slot{});
  dismissed_.reset();
  previous_input_.clear();
  HideMentions();
  choices_ = nullptr;
  review_ = nullptr;
  response_ = nullptr;
  pending_id_ = 0;
  OnModelPreferencesChanged();
  history_->RemoveAllChildViews();
  input_->SetText(u"");
  input_->ClearEditHistory();
}

void CodexPanel::ShowInputError(std::u16string_view text, CodexReplyState state) {
  if (pending()) return;
  AddMessage(false, text);
  response_->SetState(state);
  response_ = nullptr;
}

void CodexPanel::Begin(int id, std::u16string_view instruction) {
  auto bindings = mentions_;
  for (auto& slot : bindings) {
    if (slot.bound) slot.bound->start -= input_->GetText().find(instruction);
    slot.detached.reset();
    slot.detached_input.clear();
  }
  mentions_.assign(1, Slot{});
  dismissed_.reset();
  previous_input_.clear();
  HideMentions();
  AddMessage(true, instruction);
  auto* actions = history_->AddChildView(std::make_unique<views::View>());
  auto* row = actions->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kHorizontal, gfx::Insets(), 8));
  row->set_main_axis_alignment(views::LayoutAlignment::kEnd);
  actions->AddChildView(std::make_unique<ChatActionButton>(vector_icons::kContentCopyIcon, IDS_APP_COPY,
      base::BindRepeating([](const std::u16string& command) {
    ui::ScopedClipboardWriter(ui::ClipboardBuffer::kCopyPaste).WriteText(command);
  }, std::u16string(instruction))));
  actions->AddChildView(std::make_unique<ChatActionButton>(vector_icons::kEditIcon, IDS_CROFFICE_EDIT,
      base::BindRepeating([](CodexPanel* panel, const std::u16string& command, const std::vector<Slot>& saved) {
    auto* input = panel->input();
    input->RequestFocus();
    panel->dismissed_.reset();
    panel->choosing_mention_ = true;
    if (input->GetText() == command) {
      input->SetSelectedRange(gfx::Range(command.size()));
    } else {
      input->SelectAll(false);
      input->InsertOrReplaceText(command);
    }
    panel->mentions_ = saved;
    panel->previous_input_ = command;
    panel->choosing_mention_ = false;
    panel->UpdateMentions();
  }, base::Unretained(this), std::u16string(instruction), std::move(bindings))));
  AddMessage(false, GetStringUTF16(IDS_CROFFICE_AI_WORKING));
  pending_id_ = id;
  input_->SetText(u"");
  input_->ClearEditHistory();
}

void CodexPanel::ShowToolActivity(int id, int label, std::string detail, bool completed) {
  if (!pending() || pending_id_ != id) return;
  auto text = GetStringUTF16(label);
  if (!detail.empty()) text += u"\n" + base::UTF8ToUTF16(detail);
  if (!completed) {
    SetResult(id, text, CodexReplyState::kInterpreting);
    return;
  }
  auto index = history_->GetIndexOf(response_->parent()).value();
  auto* activity = history_->AddChildViewAt(std::make_unique<views::Label>(text), index);
  activity->SetMultiLine(true);
  activity->SetAllowCharacterBreak(true);
  activity->SetSelectable(true);
  activity->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
  activity->SetEnabledColor(ui::kColorSysOnSurfaceSecondary);
  SetResult(id, GetStringUTF16(IDS_CROFFICE_AI_WORKING), CodexReplyState::kInterpreting);
}

void CodexPanel::ShowChoices(int id, std::u16string text, bool can_apply, base::RepeatingClosure apply,
                             base::RepeatingClosure choose, base::RepeatingClosure cancel) {
  if (!id || pending_id_ != id) return;
  SetResult(id, text, CodexReplyState::kApplying);
  response_->SetState(CodexReplyState::kNeedsDetail);
  choices_ = history_->AddChildView(std::make_unique<views::View>());
  auto* layout = choices_->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kVertical, gfx::Insets(), 4));
  layout->set_cross_axis_alignment(views::LayoutAlignment::kStart);
  auto add = [&](int label, base::RepeatingClosure action) {
    auto* link = choices_->AddChildView(std::make_unique<views::Link>(GetStringUTF16(label)));
    link->SetCallback(std::move(action));
    return link;
  };
  add(IDS_CROFFICE_ICON_APPLY, std::move(apply))->SetEnabled(can_apply);
  add(IDS_CROFFICE_ICON_CHOOSE, std::move(choose));
  add(IDS_CROFFICE_CANCEL, std::move(cancel));
  reveal_latest_ = true;
}

void CodexPanel::SetResult(int id, std::u16string_view text, CodexReplyState state) {
  if (!id || pending_id_ != id) return;
  if (choices_) history_->RemoveChildViewT(std::exchange(choices_, nullptr).get());
  reveal_latest_ |= scroll_->GetVisibleRect().bottom() >= history_->height() - 1;
  response_->SetText(text);
  response_->SetState(state);
  if (state != CodexReplyState::kApplying && state != CodexReplyState::kInterpreting) {
    response_ = nullptr;
    pending_id_ = 0;
    if (refresh_options_after_turn_) OnModelPreferencesChanged();
  }
}

BEGIN_METADATA(CodexPanel)
END_METADATA
}  // namespace croffice
