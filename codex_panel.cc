#include "crOffice/codex_panel.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

#include "base/functional/bind.h"
#include "base/i18n/rtl.h"
#include "base/numerics/safe_conversions.h"
#include "cc/paint/paint_flags.h"
#include "components/vector_icons/vector_icons.h"
#include "crOffice/grit/croffice_strings.h"
#include "libcr/overlay_scroll_bar.h"
#include "ui/base/clipboard/scoped_clipboard_writer.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/color/color_id.h"
#include "ui/color/color_provider.h"
#include "ui/events/event.h"
#include "ui/gfx/animation/slide_animation.h"
#include "ui/gfx/animation/throb_animation.h"
#include "ui/gfx/canvas.h"
#include "ui/gfx/geometry/transform_util.h"
#include "ui/gfx/paint_vector_icon.h"
#include "ui/gfx/scoped_canvas.h"
#include "ui/gfx/text_utils.h"
#include "ui/strings/grit/ui_strings.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/background.h"
#include "ui/views/border.h"
#include "ui/views/controls/button/image_button_factory.h"
#include "ui/views/controls/highlight_path_generator.h"
#include "ui/views/controls/label.h"
#include "ui/views/controls/link.h"
#include "ui/views/controls/resize_area.h"
#include "ui/views/controls/scroll_view.h"
#include "ui/views/controls/textarea/textarea.h"
#include "ui/views/layout/box_layout.h"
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

class CommandInput : public views::Textarea {
  METADATA_HEADER(CommandInput, views::Textarea)
 public:
  explicit CommandInput(base::RepeatingClosure send) : send_(std::move(send)) {
    SetBackgroundEnabled(false);
    SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(2, 4)));
    RemoveHoverEffect();
  }
  using Textarea::ExecuteTextEditCommand;
 private:
  void OnFocus() override {
    Textarea::OnFocus();
    parent()->SetBorder(ComposerBorder(true));
  }

  void OnBlur() override {
    Textarea::OnBlur();
    if (parent()) parent()->SetBorder(ComposerBorder(false));
  }

  bool PreHandleKeyPressed(const ui::KeyEvent& event) override {
    if (event.key_code() == ui::VKEY_RETURN && IsIMEComposing()) return true;
    if (event.key_code() == ui::VKEY_RETURN && !event.IsShiftDown()) {
      if (!event.is_repeat()) send_.Run();
      return true;
    }
    return Textarea::PreHandleKeyPressed(event);
  }
  base::RepeatingClosure send_;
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

views::Button* Action(views::View* parent, const gfx::VectorIcon& icon, int name, base::RepeatingClosure callback) {
  auto* button = parent->AddChildView(views::CreateVectorImageButtonWithNativeTheme(std::move(callback), icon, 18));
  const auto label = gfx::RemoveAccelerator(GetStringUTF16(name));
  button->SetTooltipText(label);
  button->GetViewAccessibility().SetName(label);
  button->SetPreferredSize(gfx::Size(32, 32));
  button->SetRequestFocusOnPress(false);
  return button;
}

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

CodexPanel::CodexPanel(base::RepeatingClosure send, base::RepeatingClosure fresh, base::RepeatingClosure close) {
  auto* layout = SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kHorizontal));
  auto* grip = AddChildView(std::make_unique<views::ResizeArea>(this));
  grip->SetPreferredSize(gfx::Size(6, 0));
  grip->SetBorder(views::CreateSolidSidedBorder(gfx::Insets::TLBR(0, 1, 0, 0), ui::kColorSysDivider));
  grip->GetViewAccessibility().SetName(GetStringUTF16(IDS_CROFFICE_CODEX_EDIT));
  SetBackground(views::CreateSolidBackground(ui::kColorSysSurface));
  auto* body = AddChildView(std::make_unique<views::View>());
  layout->SetFlexForView(body, 1);
  auto* column = body->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kVertical, gfx::Insets(10), 8));
  auto* header = body->AddChildView(std::make_unique<views::View>());
  auto* bar = header->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kHorizontal));
  auto* title = header->AddChildView(std::make_unique<views::Label>(GetStringUTF16(IDS_CROFFICE_CODEX_TITLE)));
  title->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
  bar->SetFlexForView(title, 1);
  fresh_ = Action(header, vector_icons::kAdd2Icon, IDS_CROFFICE_CODEX_FRESH, std::move(fresh));
  Action(header, vector_icons::kCloseIcon, IDS_CROFFICE_CLOSE, std::move(close));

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

  auto* composer = body->AddChildView(std::make_unique<views::View>());
  composer->SetBackground(views::CreateRoundedRectBackground(ui::kColorSysSurface2, kComposerRadius));
  composer->SetBorder(ComposerBorder(false));
  auto* row = composer->SetLayoutManager(std::make_unique<views::BoxLayout>(
      Orientation::kHorizontal, gfx::Insets(8), 4));
  row->set_cross_axis_alignment(views::LayoutAlignment::kEnd);
  input_ = composer->AddChildView(std::make_unique<CommandInput>(send));
  input_->SetPreferredSize(gfx::Size(0, 48));
  send_ = composer->AddChildView(std::make_unique<ChatActionButton>(vector_icons::kSendIcon, IDS_CROFFICE_CODEX_SEND,
      std::move(send), views::IconColors(ui::kColorSysOnSecondaryContainer, ui::kColorIconDisabled, ui::kColorSysOnSecondaryContainer)));
  send_->SetPreferredSize(gfx::Size(0, 32));
  send_->SetBackground(views::CreateRoundedRectBackground(ui::kColorSysSecondaryContainer, 16));
  row->SetFlexForView(input_, 818);
  row->SetFlexForView(send_, 182);
  SetPreferredSize(gfx::Size(requested_width_, 0));
  SetVisible(false);
}

CodexPanel::~CodexPanel() = default;

void CodexPanel::SetAvailableWidth(int width) {
  available_width_ = width;
  const int maximum = std::max(1, width / 2);
  SetPreferredSize(gfx::Size(std::clamp(requested_width_, std::min(250, maximum), maximum), 0));
}

void CodexPanel::OnResize(int amount, bool done) {
  if (!drag_width_) drag_width_ = width();
  const int maximum = std::max(1, available_width_ / 2);
  requested_width_ = std::clamp(*drag_width_ - amount, std::min(250, maximum), maximum);
  SetAvailableWidth(available_width_);
  if (done) drag_width_.reset();
}

bool CodexPanel::CanSend() const { return send_->GetEnabled() && !pending(); }

void CodexPanel::EditInputHistory(bool redo) {
  static_cast<CommandInput*>(input_.get())->ExecuteTextEditCommand(
      redo ? ui::TextEditCommand::REDO : ui::TextEditCommand::UNDO);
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
  auto* link = review_->AddChildView(std::make_unique<views::Link>(GetStringUTF16(IDS_CROFFICE_AI_VIEW_LAST_EDIT)));
  link->SetFocusBehavior(views::View::FocusBehavior::ACCESSIBLE_ONLY);
  link->SetCallback(std::move(show_last));
  reveal_latest_ |= scroll_->GetVisibleRect().bottom() >= history_->height() - 1;
}

void CodexPanel::Reset() {
  review_ = nullptr;
  response_ = nullptr;
  pending_id_ = 0;
  history_->RemoveAllChildViews();
  input_->SetText(u"");
  input_->ClearEditHistory();
}

void CodexPanel::Begin(int id, std::u16string_view instruction) {
  AddMessage(true, instruction);
  auto* actions = history_->AddChildView(std::make_unique<views::View>());
  auto* row = actions->SetLayoutManager(std::make_unique<views::BoxLayout>(Orientation::kHorizontal, gfx::Insets(), 8));
  row->set_main_axis_alignment(views::LayoutAlignment::kEnd);
  actions->AddChildView(std::make_unique<ChatActionButton>(vector_icons::kContentCopyIcon, IDS_APP_COPY,
      base::BindRepeating([](const std::u16string& command) {
    ui::ScopedClipboardWriter(ui::ClipboardBuffer::kCopyPaste).WriteText(command);
  }, std::u16string(instruction))));
  actions->AddChildView(std::make_unique<ChatActionButton>(vector_icons::kEditIcon, IDS_CROFFICE_EDIT,
      base::BindRepeating([](CodexPanel* panel, const std::u16string& command) {
    auto* input = panel->input();
    input->RequestFocus();
    if (input->GetText() == command) {
      input->SetSelectedRange(gfx::Range(command.size()));
      return;
    }
    input->SelectAll(false);
    input->InsertOrReplaceText(command);
  }, base::Unretained(this), std::u16string(instruction))));
  AddMessage(false, GetStringUTF16(IDS_CROFFICE_AI_WORKING));
  pending_id_ = id;
  input_->SetText(u"");
  input_->ClearEditHistory();
}

void CodexPanel::SetResult(int id, std::u16string_view text, CodexReplyState state) {
  if (!id || pending_id_ != id) return;
  reveal_latest_ |= scroll_->GetVisibleRect().bottom() >= history_->height() - 1;
  response_->SetText(text);
  response_->SetState(state);
  if (state != CodexReplyState::kApplying && state != CodexReplyState::kInterpreting) {
    response_ = nullptr;
    pending_id_ = 0;
  }
}

BEGIN_METADATA(CodexPanel)
END_METADATA
}  // namespace croffice
