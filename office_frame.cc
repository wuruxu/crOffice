#include "crOffice/office_frame.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "base/callback_list.h"
#include "base/functional/bind.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/scoped_observation.h"
#include "chrome/app/vector_icons/vector_icons.h"
#include "cc/paint/paint_flags.h"
#include "third_party/skia/include/core/SkPath.h"
#include "third_party/skia/include/core/SkPathBuilder.h"
#include "third_party/skia/include/core/SkRRect.h"
#include "crOffice/grit/croffice_strings.h"
#include "crOffice/toolbar_controls.h"
#include "libcr/titlebar_controls.h"
#include "ui/base/hit_test.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/base/pointer/touch_ui_controller.h"
#include "ui/base/ui_base_features.h"
#include "base/task/thread_pool.h"
#include "components/vector_icons/vector_icons.h"
#include "crOffice/office_settings.h"
#include "libcr/install_result_bubble.h"
#include "libcr/linux_desktop_application.h"
#include "libcr/options_menu.h"
#include "ui/base/accelerators/accelerator.h"
#include "ui/base/resource/resource_bundle.h"
#include "ui/compositor/layer.h"
#include "ui/views/focus/focus_manager.h"
#include "ui/views/view_tracker.h"
#include "ui/views/view_utils.h"
#include "ui/color/color_provider.h"
#include "ui/gfx/canvas.h"
#include "ui/gfx/color_utils.h"
#include "ui/gfx/geometry/rrect_f.h"
#include "ui/gfx/shadow_value.h"
#include "ui/gfx/skia_paint_util.h"
#include "ui/strings/grit/ui_strings.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/animation/ink_drop.h"
#include "ui/views/animation/ink_drop_host.h"
#include "ui/views/border.h"
#include "ui/views/controls/button/image_button.h"
#include "ui/views/controls/button/image_button_factory.h"
#include "ui/views/controls/highlight_path_generator.h"
#include "ui/views/controls/image_view.h"
#include "ui/views/controls/label.h"
#include "ui/views/controls/separator.h"
#include "ui/views/controls/scroll_view.h"
#include "ui/views/layout/box_layout.h"
#include "ui/views/rect_based_targeting_utils.h"
#include "ui/views/view_targeter.h"
#include "ui/views/view_targeter_delegate.h"
#include "ui/views/widget/widget.h"
#include "ui/views/widget/widget_delegate.h"
#include "ui/views/widget/widget_observer.h"
#include "ui/views/window/client_view.h"
#include "ui/views/window/frame_view.h"
#include "ui/views/window/hit_test_utils.h"

#if defined(USE_AURA)
#include "ui/aura/env.h"
#endif

namespace croffice {
namespace {

constexpr int kHeight = libcr::kTitlebarControlSize;
constexpr int kShadowMargin = 12;
constexpr int kResizeBorder = 6;

class CloseButtonTargeterDelegate : public views::ViewTargeterDelegate {
 public:
  bool DoesIntersectRect(const views::View* target,
                         const gfx::Rect& rect) const override {
    if (!views::UsePointBasedTargeting(rect)) {
      return ViewTargeterDelegate::DoesIntersectRect(target, rect);
    }
#if defined(USE_AURA)
    if (aura::Env::GetInstance()->is_touch_down()) {
      return ViewTargeterDelegate::DoesIntersectRect(target, rect);
    }
#endif
    return target->GetMirroredRect(target->GetContentsBounds()).Intersects(rect);
  }
};

class DocumentTab : public views::Button, public views::FocusChangeListener {
  METADATA_HEADER(DocumentTab, views::Button)
 public:
  DocumentTab(OfficeTabModel* model, size_t index)
      : views::Button(base::BindRepeating(&OfficeTabModel::SelectTab, base::Unretained(model), index)) {
    SetRequestFocusOnPress(false);
    SetNotifyEnterExitOnChild(true);
    GetViewAccessibility().SetRole(ax::mojom::Role::kTab);
    icon_ = AddChildView(std::make_unique<views::ImageView>());
    icon_->SetImageSize(gfx::Size(20, 20));
    label_ = AddChildView(std::make_unique<views::Label>());
    label_->SetEnabledColor(ui::kColorSysOnSurfaceSecondary);
    label_->SetHorizontalAlignment(gfx::ALIGN_TO_HEAD);
    label_->SetElideBehavior(gfx::ELIDE_MIDDLE);
    label_->SetSubpixelRenderingEnabled(false);
    icon_->SetCanProcessEventsWithinSubtree(false);
    label_->SetCanProcessEventsWithinSubtree(false);
    close_ = AddChildView(views::CreateVectorImageButton(
        base::BindRepeating(&OfficeTabModel::CloseTab, base::Unretained(model), index)));
    close_->SetEventTargeter(std::make_unique<views::ViewTargeter>(
        std::make_unique<CloseButtonTargeterDelegate>()));
    close_->SetRequestFocusOnPress(false);
    close_->SetFocusBehavior(FocusBehavior::ACCESSIBLE_ONLY);
    close_->SetVisible(false);
    close_->SetInstallFocusRingOnFocus(true);
    close_->SetAnimationDuration(base::TimeDelta());
    auto* ink = views::InkDrop::Get(close_);
    ink->SetLayerRegion(views::LayerRegion::kAbove);
    ink->SetHighlightOpacity(0.16f);
    ink->SetVisibleOpacity(0.14f);
    ink->SetBaseColorCallback(base::BindRepeating(&DocumentTab::CloseInkColor, base::Unretained(this)));
    ink->GetInkDrop()->SetHoverHighlightFadeDuration(base::TimeDelta());
    UpdateCloseButton();
    touch_subscription_ = ui::TouchUiController::Get()->RegisterCallback(
        base::BindRepeating(&DocumentTab::UpdateCloseButton, base::Unretained(this)));
    close_->SetTooltipText(l10n_util::GetStringUTF16(IDS_APP_ACCNAME_CLOSE));
    views::SetHitTestComponent(this, HTCLIENT);
  }
  void Update(const std::u16string& title, const ui::ImageModel& icon, bool selected) {
    if (label_->GetText() != title) {
      label_->SetText(title);
      SetTooltipText(title);
      GetViewAccessibility().SetName(title);
      close_->GetViewAccessibility().SetName(l10n_util::GetStringUTF16(IDS_APP_ACCNAME_CLOSE) + u" " + title);
    }
    if (icon_->GetImageModel() != icon) icon_->SetImage(icon);
    if (selected_ == selected) return;
    selected_ = selected;
    GetViewAccessibility().SetIsSelected(selected);
    label_->SetEnabledColor(selected ? ui::kColorSysOnSurface : ui::kColorSysOnSurfaceSecondary);
    UpdateCloseIcon();
    UpdateCloseVisibility();
    SchedulePaint();
  }
  void OnMouseEntered(const ui::MouseEvent& event) override {
    views::Button::OnMouseEntered(event);
    hovered_ = true;
    UpdateCloseVisibility();
  }
  void OnMouseExited(const ui::MouseEvent& event) override {
    views::Button::OnMouseExited(event);
    hovered_ = false;
    UpdateCloseVisibility();
  }
  void AddedToWidget() override {
    views::Button::AddedToWidget();
    if (auto* manager = GetFocusManager()) focus_observation_.Observe(manager);
  }
  void RemovedFromWidget() override {
    focus_observation_.Reset();
    hovered_ = false;
    close_->SetVisible(selected_);
    views::Button::RemovedFromWidget();
  }
  void OnDidChangeFocus(views::View* before, views::View* after) override {
    if (Contains(before) || Contains(after)) UpdateCloseVisibility();
  }
  void Layout(PassKey) override {
    icon_->SetBounds(14, 10, 20, 20);
    const int target = close_->GetPreferredSize().width();
    const int x = width() - 20 - target / 2;
    label_->SetBounds(40, 4, std::max(0, x - 42), height() - 4);
    const int y = std::clamp(20 - target / 2, 0, std::max(0, height() - target));
    close_->SetBounds(x, y, target, target);
  }
  void OnPaintBackground(gfx::Canvas* canvas) override {
    cc::PaintFlags paint;
    paint.setAntiAlias(true);
    if (selected_) {
      const float w = width(), h = height();
      SkPathBuilder path;
      path.moveTo(0, h).cubicTo(5, h, 8, h - 3, 8, h - 8)
          .lineTo(8, 14).cubicTo(8, 8, 12, 4, 18, 4)
          .lineTo(w - 18, 4).cubicTo(w - 12, 4, w - 8, 8, w - 8, 14)
          .lineTo(w - 8, h - 8).cubicTo(w - 8, h - 3, w - 5, h, w, h).close();
      paint.setColor(GetColorProvider()->GetColor(OfficeToolbarBackgroundColor(*this)));
      canvas->DrawPath(path.detach(), paint);
    } else {
      if (GetState() == STATE_HOVERED || GetState() == STATE_PRESSED) {
        paint.setColor(GetColorProvider()->GetColor(ui::kColorSysStateHeaderHover));
        canvas->DrawRoundRect(gfx::Rect(4, 4, width() - 8, height() - 6), 8, paint);
      }
      canvas->DrawLine(gfx::Point(width() - 1, 10), gfx::Point(width() - 1, height() - 10),
                       GetColorProvider()->GetColor(ui::kColorSysOnHeaderDivider));
    }
  }
 private:
  void UpdateCloseVisibility() {
    close_->SetVisible(selected_ || hovered_ || HasFocus() || close_->HasFocus());
  }
  // Follow Chrome's TabCloseButton metrics and glyph selection.
  int CloseIconSize() const {
    if (ui::TouchUiController::Get()->touch_ui()) return 24;
    return features::IsRoundedIconsEnabled() ? 14 : 16;
  }
  void UpdateCloseIcon() {
    const auto& icon = features::IsRoundedIconsEnabled() ? kCloseWeight500CustomIcon : kCloseTabChromeRefreshOldIcon;
    close_->SetImageModel(STATE_NORMAL, ui::ImageModel::FromVectorIcon(icon,
        selected_ ? ui::kColorSysOnSurface : ui::kColorSysOnSurfaceSecondary, CloseIconSize()));
  }
  void UpdateCloseButton() {
    const int target = CloseIconSize() + 12;
    close_->SetPreferredSize(gfx::Size(target, target));
    const gfx::Insets insets = ui::TouchUiController::Get()->touch_ui() ? gfx::Insets(8) : gfx::Insets::VH(5, 6);
    close_->SetBorder(views::CreateEmptyBorder(insets));
    views::InstallCircleHighlightPathGenerator(close_, insets);
    UpdateCloseIcon();
  }
  SkColor CloseInkColor() const {
    if (!GetWidget()) return SK_ColorBLACK;
    const bool active = GetWidget()->ShouldPaintAsActive();
    const auto background = selected_ ? OfficeToolbarBackgroundColor(*this) :
                            active ? ui::kColorSysHeader : ui::kColorSysHeaderInactive;
    return color_utils::GetColorWithMaxContrast(GetColorProvider()->GetColor(background));
  }
  bool selected_ = false;
  bool hovered_ = false;
  raw_ptr<views::ImageView> icon_;
  raw_ptr<views::Label> label_;
  raw_ptr<views::ImageButton> close_;
  base::CallbackListSubscription touch_subscription_;
  base::ScopedObservation<views::FocusManager, views::FocusChangeListener> focus_observation_{this};
};
BEGIN_METADATA(DocumentTab)
END_METADATA

class OfficeOptions : public libcr::OptionsMenuView {
  METADATA_HEADER(OfficeOptions, libcr::OptionsMenuView)
 public:
  explicit OfficeOptions(base::RepeatingCallback<void(int)> action) {
    using l10n_util::GetStringUTF16;
    AddThemeSelector(OfficeTheme(), {GetStringUTF16(IDS_CROFFICE_THEME_SYSTEM),
        GetStringUTF16(IDS_CROFFICE_THEME_LIGHT), GetStringUTF16(IDS_CROFFICE_THEME_DARK)},
        base::BindRepeating(&OfficeOptions::SelectTheme, base::Unretained(this)));
    AddMenuSeparator();
    AddMenuItem(base::BindRepeating(action, IDS_CROFFICE_FULLSCREEN),
                GetStringUTF16(IDS_CROFFICE_FULLSCREEN), u"F11", &kFullscreenIcon);
    AddMenuItem(base::BindRepeating(action, IDS_CROFFICE_SETTINGS),
                GetStringUTF16(IDS_CROFFICE_SETTINGS), {}, &vector_icons::kSettingsIcon);
    AddMenuSeparator();
    AddMenuItem(base::BindRepeating(action, IDS_CROFFICE_ABOUT),
                GetStringUTF16(IDS_CROFFICE_ABOUT), {}, &kInfoIcon);
    AddMenuItem(base::BindRepeating(action, IDS_CROFFICE_INSTALL_ON_DEVICE),
                GetStringUTF16(IDS_CROFFICE_INSTALL_ON_DEVICE), {}, &vector_icons::kInstallDesktopIcon);
    for (views::View* child : children()) {
      if (auto* button = views::AsViewClass<views::Button>(child)) {
        AddFocusableButton(button);
        continue;
      }
      for (views::View* subview : child->children()) {
        if (auto* toggle = views::AsViewClass<libcr::ThemeToggleButton>(subview)) AddFocusableButton(toggle);
      }
    }
    for (auto key : {ui::VKEY_UP, ui::VKEY_DOWN, ui::VKEY_TAB})
      AddAccelerator(ui::Accelerator(key, ui::EF_NONE));
    AddAccelerator(ui::Accelerator(ui::VKEY_TAB, ui::EF_SHIFT_DOWN));
  }
  void FocusFirst() { buttons_.front()->RequestFocus(); }
  bool AcceleratorPressed(const ui::Accelerator& key) override {
    auto current = std::ranges::find(buttons_, GetFocusManager()->GetFocusedView());
    const bool back = key.key_code() == ui::VKEY_UP || key.IsShiftDown();
    if (current == buttons_.end()) {
      (back ? buttons_.back() : buttons_.front())->RequestFocus();
      return true;
    }
    size_t i = current - buttons_.begin();
    buttons_[(i + (back ? buttons_.size() - 1 : 1)) % buttons_.size()]->RequestFocus();
    return true;
  }
 private:
  void AddFocusableButton(views::Button* button) {
    button->SetFocusBehavior(FocusBehavior::ALWAYS);
    button->SetRequestFocusOnPress(false);
    buttons_.push_back(button);
  }
  std::vector<raw_ptr<views::Button>> buttons_;
  void SelectTheme(libcr::ThemeMode mode) {
    SetOfficeTheme(mode);
    SetThemeMode(mode);
  }
};
BEGIN_METADATA(OfficeOptions)
END_METADATA

class MenuOverlay : public views::View {
  METADATA_HEADER(MenuOverlay, views::View)
 public:
  explicit MenuOverlay(base::RepeatingClosure dismiss) : dismiss_(std::move(dismiss)) {
    SetPaintToLayer();
    layer()->SetFillsBoundsOpaquely(false);
  }
  bool OnMousePressed(const ui::MouseEvent&) override { dismiss_.Run(); return true; }
  void OnGestureEvent(ui::GestureEvent* event) override {
    if (event->type() == ui::EventType::kGestureTap) {
      event->SetHandled();
      dismiss_.Run();
    }
  }
 private:
  base::RepeatingClosure dismiss_;
};
BEGIN_METADATA(MenuOverlay)
END_METADATA

class OfficeFrame : public views::FrameView, public views::WidgetObserver {
  METADATA_HEADER(OfficeFrame, views::FrameView)
 public:
  OfficeFrame(views::Widget* widget, OfficeTabModel* commands,
              base::RepeatingClosure& refresh)
      : widget_(widget), commands_(commands) {
    icon_ = AddChildView(std::make_unique<views::ImageView>(OfficeAppIcon(20)));
    icon_->SetCanProcessEventsWithinSubtree(false);
    scroll_ = AddChildView(std::make_unique<views::ScrollView>(views::ScrollView::ScrollWithLayers::kEnabled));
    scroll_->SetUseContentsPreferredSize(true);
    scroll_->SetTreatAllScrollEventsAsHorizontal(true);
    scroll_->SetHorizontalScrollBarMode(views::ScrollView::ScrollBarMode::kHiddenButEnabled);
    scroll_->SetVerticalScrollBarMode(views::ScrollView::ScrollBarMode::kDisabled);
    scroll_->SetBackgroundColor(std::nullopt);
    tabs_ = scroll_->SetContents(std::make_unique<views::View>());
    tabs_->SetLayoutManager(std::make_unique<views::BoxLayout>(views::BoxLayout::Orientation::kHorizontal));
    tab_scroll_sync_ = scroll_->EnableScrollSynchronization();
    tabs_->GetViewAccessibility().SetRole(ax::mojom::Role::kTabList);
    add_ = AddChildView(views::CreateVectorImageButtonWithNativeTheme(
        base::BindRepeating(&OfficeTabModel::ExecuteCommand, base::Unretained(commands), IDS_CROFFICE_NEW, 0),
        kAddIcon, 18));
    views::InstallCircleHighlightPathGenerator(add_, gfx::Insets(2));
    auto* ink = views::InkDrop::Get(add_);
    ink->SetLayerRegion(views::LayerRegion::kAbove);
    ink->SetHighlightOpacity(kAddButtonHoverOpacity);
    add_->SetTooltipText(l10n_util::GetStringUTF16(IDS_CROFFICE_NEW));
    add_->GetViewAccessibility().SetName(l10n_util::GetStringUTF16(IDS_CROFFICE_NEW));
    add_->SetRequestFocusOnPress(false);
    views::SetHitTestComponent(add_, HTCLIENT);
    options_ = AddChildView(std::make_unique<libcr::TitlebarIconButton>(
        base::BindRepeating(&OfficeFrame::OpenMenu, weak_.GetWeakPtr()), kBrowserToolsTouchOldIcon));
    options_->SetMenuTooltips(l10n_util::GetStringUTF16(IDS_APP_ACCNAME_MENU), {});
    options_->SetFocusBehavior(FocusBehavior::ALWAYS);
    options_->SetRequestFocusOnPress(false);
    views::SetHitTestComponent(options_, HTCLIENT);
    AddAccelerator(ui::Accelerator(ui::VKEY_ESCAPE, ui::EF_NONE));
    separator_ = AddChildView(std::make_unique<views::Separator>());
    separator_->SetOrientation(views::Separator::Orientation::kVertical);
    separator_->SetColorId(ui::kColorSysOnHeaderDivider);
    minimize_ = Caption(libcr::CaptionButtonType::kMinimize, IDS_APP_ACCNAME_MINIMIZE,
                        base::BindRepeating(&views::Widget::Minimize, widget->GetWeakPtr()));
    maximize_ = Caption(libcr::CaptionButtonType::kMaximize, IDS_APP_ACCNAME_MAXIMIZE,
                        base::BindRepeating(&views::Widget::Maximize, widget->GetWeakPtr()));
    restore_ = Caption(libcr::CaptionButtonType::kRestore, IDS_APP_ACCNAME_RESTORE,
                       base::BindRepeating(&views::Widget::Restore, widget->GetWeakPtr()));
    close_ = Caption(libcr::CaptionButtonType::kClose, IDS_APP_ACCNAME_CLOSE,
                     base::BindRepeating(&views::Widget::Close, widget->GetWeakPtr()));
    close_->SetPaintToLayer();
    close_->layer()->SetFillsBoundsOpaquely(false);
    observation_.Observe(widget);
    refresh = base::BindRepeating(&OfficeFrame::RefreshCommands, weak_.GetWeakPtr());
    RefreshCommands();
  }

  gfx::Rect GetBoundsForClientView() const override {
    auto bounds = GetLocalBounds();
    bounds.Inset(ClientInsets());
    return bounds;
  }

  gfx::Rect GetWindowBoundsForClientBounds(const gfx::Rect& bounds) const override {
    auto window = bounds;
    window.Inset(-ClientInsets());
    return window;
  }

  gfx::Size GetMinimumSize() const override {
    const int extra = 2 * ShadowMargin();
    return {600 + extra, 360 + extra};
  }
  bool HasWindowTitle() const override { return !widget_->IsFullscreen(); }
  bool IsWindowTitleVisible() const override { return HasWindowTitle(); }

  int NonClientHitTest(const gfx::Point& point) override {
    const auto surface = SurfaceBounds();
    if (!surface.Contains(point)) return HTNOWHERE;
    if (overlay_ || widget_->IsFullscreen()) return HTCLIENT;
    const bool titlebar = point.y() < surface.y() + kHeight;
    if (titlebar && views::GetHitTestComponent(this, point) == HTCLIENT) return HTCLIENT;
    if (!widget_->IsMaximized()) {
      const int edge = surface.x() + kResizeBorder;
      int hit = GetHTComponentForFrame(point, gfx::Insets(edge), edge, edge, widget_->widget_delegate()->CanResize());
      if (hit != HTNOWHERE) return hit;
    }
    return titlebar ? HTCAPTION : widget_->client_view()->NonClientHitTest(point);
  }

  void Layout(PassKey) override {
    widget_->client_view()->SetBoundsRect(GetBoundsForClientView());
    bool show = !widget_->IsFullscreen();
    if (!show) CloseMenu();
    for (views::View* child : children())
      if (child != widget_->client_view() && child != maximize_ && child != restore_) child->SetVisible(show);
    maximize_->SetVisible(show && !widget_->IsMaximized());
    restore_->SetVisible(show && widget_->IsMaximized());
    const auto surface = SurfaceBounds();
    const int available = std::max(0, surface.width() - 248);
    const int count = static_cast<int>(tabs_->children().size());
    const int tab_width = std::clamp(available / std::max(1, count), 112, 208);
    for (views::View* tab : tabs_->children()) {
      if (tab->GetPreferredSize().width() != tab_width)
        tab->SetPreferredSize(gfx::Size(tab_width, kHeight));
    }
    const int viewport = std::min(count * tab_width, available);
    const bool resized = scroll_->width() != viewport;
    icon_->SetBounds(surface.x() + 8, surface.y() + (kHeight - 20) / 2, 20, 20);
    scroll_->SetBounds(surface.x() + 32, surface.y(), viewport, kHeight);
    add_->SetBounds(surface.x() + viewport + 35, surface.y() + 3, 30, 30);
    if (show && active_ < tabs_->children().size() && (resized || reveal_)) {
      scroll_->DeprecatedLayoutImmediately();
      tabs_->DeprecatedLayoutImmediately();
      tabs_->children()[active_]->ScrollViewToVisible();
      reveal_ = false;
    }
    options_->SetBounds(surface.right() - 161, surface.y(), kHeight, kHeight);
    separator_->SetBounds(surface.right() - 117, surface.y() + 8, 1, 20);
    minimize_->SetBounds(surface.right() - 108, surface.y(), kHeight, kHeight);
    maximize_->SetBounds(surface.right() - 72, surface.y(), kHeight, kHeight);
    restore_->SetBoundsRect(maximize_->bounds());
    close_->SetBounds(surface.right() - 36, surface.y(), kHeight, kHeight);
    const float radius = ShadowMargin() ? kOfficeWindowCornerRadius : 0;
    close_->layer()->SetRoundedCornerRadius(
        gfx::RoundedCornersF(GetMirrored() ? radius : 0, GetMirrored() ? 0 : radius, 0, 0));
    LayoutMenu();
  }

  void ResetWindowControls() override {
    for (auto* button : {minimize_.get(), maximize_.get(), restore_.get(), close_.get()})
      button->SetState(views::Button::STATE_NORMAL);
  }

  void OnPaint(gfx::Canvas* canvas) override {
    const bool active = widget_->ShouldPaintAsActive();
    const auto color = GetColorProvider()->GetColor(active ? ui::kColorSysHeader : ui::kColorSysHeaderInactive);
    if (!ShadowMargin()) {
      canvas->FillRect(GetLocalBounds(), widget_->IsFullscreen() ? SK_ColorBLACK : color);
      return;
    }
    cc::PaintFlags paint;
    paint.setAntiAlias(true);
    paint.setColor(color);
    paint.setLooper(gfx::CreateShadowDrawLooper({gfx::ShadowValue(
        gfx::Vector2d(0, 3), 16, SkColorSetA(SK_ColorBLACK, active ? 72 : 40))}));
    constexpr float radius = kOfficeWindowCornerRadius;
    const gfx::RRectF outline(gfx::RectF(SurfaceBounds()), radius, radius, radius, radius, 0, 0, 0, 0);
    canvas->DrawPath(SkPath::RRect(SkRRect{outline}), paint);
  }
  void OnWidgetActivationChanged(views::Widget*, bool active) override {
    if (!active) CloseMenu();
    tabs_->SchedulePaint();
    SchedulePaint();
  }
  void OnWidgetShowStateChanged(views::Widget*) override { InvalidateLayout(); SchedulePaint(); }
  void OnWidgetDestroyed(views::Widget*) override { observation_.Reset(); }

 private:
  int ShadowMargin() const {
    return widget_->IsMaximized() || widget_->IsFullscreen() ? 0 : kShadowMargin;
  }
  gfx::Rect SurfaceBounds() const {
    auto bounds = GetLocalBounds();
    bounds.Inset(ShadowMargin());
    return bounds;
  }
  gfx::Insets ClientInsets() const {
    if (widget_->IsFullscreen()) return {};
    const int margin = ShadowMargin();
    const int edge = margin + (widget_->IsMaximized() ? 0 : 1);
    return gfx::Insets::TLBR(margin + kHeight, edge, edge, edge);
  }
  views::Button* Caption(libcr::CaptionButtonType type, int label, base::RepeatingClosure action) {
    auto* button = AddChildView(std::make_unique<libcr::CaptionButton>(std::move(action), type));
    button->SetTooltipText(l10n_util::GetStringUTF16(label));
    views::SetHitTestComponent(button, HTCLIENT);
    return button;
  }
  void RefreshCommands() {
    size_t count = commands_->TabCount();
    if (count != tabs_->children().size() || active_ != commands_->ActiveTab()) {
      reveal_ = true;
      active_ = commands_->ActiveTab();
      InvalidateLayout();
    }
    while (tabs_->children().size() > count)
      tabs_->RemoveChildViewT(tabs_->children().back());
    while (tabs_->children().size() < count)
      tabs_->AddChildView(std::make_unique<DocumentTab>(commands_, tabs_->children().size()));
    for (size_t i = 0; i < count; ++i)
      static_cast<DocumentTab*>(tabs_->children()[i])->Update(commands_->TabTitle(i), commands_->TabIcon(i), i == active_);
    add_->SetEnabled(commands_->IsCommandIdEnabled(IDS_CROFFICE_NEW));
  }
  void OpenMenu(const ui::Event& event) {
    if (overlay_) { CloseMenu(); return; }
    focused_before_menu_.SetView(GetFocusManager()->GetFocusedView());
    overlay_ = AddChildView(std::make_unique<MenuOverlay>(
        base::BindRepeating(&OfficeFrame::CloseMenu, weak_.GetWeakPtr())));
    menu_ = overlay_->AddChildView(std::make_unique<OfficeOptions>(
        base::BindRepeating(&OfficeFrame::MenuAction, weak_.GetWeakPtr())));
    views::SetHitTestComponent(overlay_, HTCLIENT);
    options_->SetOverlayMenuOpen(true);
    LayoutMenu();
    if (event.IsKeyEvent()) menu_->FocusFirst();
  }
  void LayoutMenu() {
    if (!overlay_) return;
    overlay_->SetBoundsRect(SurfaceBounds());
    const auto size = menu_->GetPreferredSize();
    const auto insets = menu_->GetInsets();
    int x = std::clamp(options_->bounds().right() - overlay_->x() - size.width() + insets.right(),
                       0, std::max(0, overlay_->width() - size.width()));
    menu_->SetBounds(x, kHeight - insets.top(), size.width(), size.height());
  }
  void CloseMenu() {
    if (!overlay_) return;
    const bool restore_focus = menu_->Contains(GetFocusManager()->GetFocusedView());
    menu_ = nullptr;
    auto* overlay = overlay_.get();
    overlay_ = nullptr;
    RemoveChildViewT(overlay);
    options_->SetOverlayMenuOpen(false);
    if (auto* focus = focused_before_menu_.view(); restore_focus && focus && widget_->IsActive())
      focus->RequestFocus();
    focused_before_menu_.SetView(nullptr);
  }
  bool AcceleratorPressed(const ui::Accelerator& key) override {
    if (key.key_code() != ui::VKEY_ESCAPE || !overlay_) return false;
    CloseMenu();
    return true;
  }
  void MenuAction(int id) {
    CloseMenu();
    switch (id) {
      case IDS_CROFFICE_FULLSCREEN: commands_->ExecuteCommand(id, 0); break;
      case IDS_CROFFICE_SETTINGS: ShowOfficeSettings(widget_); break;
      case IDS_CROFFICE_ABOUT: ShowOfficeAbout(widget_); break;
      case IDS_CROFFICE_INSTALL_ON_DEVICE: {
        libcr::LinuxDesktopApplication app;
        app.app_id = "crOffice";
        app.name = "crOffice";
        app.comment = l10n_util::GetStringUTF8(IDS_CROFFICE_ABOUT_DESCRIPTION);
        app.categories = "Office;";
        app.icon_svg = ui::ResourceBundle::GetSharedInstance().LoadDataResourceString(IDR_CROFFICE_APP_ICON);
        base::ThreadPool::PostTaskAndReplyWithResult(FROM_HERE, {base::MayBlock()},
            base::BindOnce(&libcr::InstallLinuxDesktopApplication, std::move(app)),
            base::BindOnce(&OfficeFrame::InstallFinished, weak_.GetWeakPtr()));
        break;
      }
    }
  }
  void InstallFinished(bool ok) {
    install_result_.Show(options_, l10n_util::GetStringUTF16(ok ?
        IDS_CROFFICE_INSTALL_ON_DEVICE_SUCCESS : IDS_CROFFICE_INSTALL_ON_DEVICE_FAILED));
  }

  raw_ptr<views::Widget> widget_;
  raw_ptr<OfficeTabModel> commands_;
  raw_ptr<views::ScrollView> scroll_;
  raw_ptr<views::View> tabs_;
  std::unique_ptr<views::ScrollView::ScopedScrollSynchronizer> tab_scroll_sync_;
  raw_ptr<views::ImageButton> add_;
  size_t active_ = 0;
  bool reveal_ = true;
  raw_ptr<libcr::TitlebarIconButton> options_;
  raw_ptr<views::Separator> separator_;
  raw_ptr<views::Button> minimize_, maximize_, restore_, close_;
  raw_ptr<views::ImageView> icon_;
  raw_ptr<MenuOverlay> overlay_ = nullptr;
  raw_ptr<OfficeOptions> menu_ = nullptr;
  views::ViewTracker focused_before_menu_;
  libcr::InstallResultBubbleController install_result_;
  base::ScopedObservation<views::Widget, views::WidgetObserver> observation_{this};
  base::WeakPtrFactory<OfficeFrame> weak_{this};
};

BEGIN_METADATA(OfficeFrame)
END_METADATA
}  // namespace

std::unique_ptr<views::FrameView> CreateOfficeFrame(
    views::Widget* widget, OfficeTabModel* commands,
    base::RepeatingClosure& refresh_commands) {
  return std::make_unique<OfficeFrame>(widget, commands, refresh_commands);
}
}  // namespace croffice
