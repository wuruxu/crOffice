#include "crOffice/office_window.h"

#include <algorithm>
#include <map>
#include <memory>
#include <utility>

#include "base/command_line.h"
#include "base/functional/bind.h"
#include "base/files/file_util.h"
#include "base/memory/raw_ref.h"
#include "base/memory/weak_ptr.h"
#include "base/run_loop.h"
#include "base/task/single_thread_task_runner.h"
#include "chrome/app/vector_icons/vector_icons.h"
#include "components/vector_icons/vector_icons.h"
#include "crOffice/grit/croffice_strings.h"
#include "crOffice/office_editor.h"
#include "crOffice/office_frame.h"
#include "crOffice/office_settings.h"
#include "crOffice/toolbar_controls.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/menu_source_utils.h"
#include "ui/base/metadata/metadata_impl_macros.h"
#include "ui/events/event.h"
#include "ui/gfx/geometry/rounded_corners_f.h"
#include "ui/gfx/text_utils.h"
#include "ui/strings/grit/ui_strings.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/border.h"
#include "ui/views/controls/button/image_button.h"
#include "ui/views/controls/button/image_button_factory.h"
#include "ui/views/controls/button/menu_button.h"
#include "ui/views/controls/menu/menu_runner.h"
#include "ui/views/controls/separator.h"
#include "ui/views/layout/box_layout.h"
#include "ui/views/widget/widget.h"
#include "ui/views/widget/widget_delegate.h"
#include "ui/views/window/frame_view.h"

namespace croffice {
namespace {

class WorkspaceRoot : public views::View {
  METADATA_HEADER(WorkspaceRoot, views::View)
 public:
  explicit WorkspaceRoot(base::RepeatingCallback<bool(const ui::Accelerator&)> dispatch)
      : dispatch_(std::move(dispatch)) {
    AddAccelerator(ui::Accelerator(ui::VKEY_F9, ui::EF_NONE));
    AddAccelerator(ui::Accelerator(ui::VKEY_F9, ui::EF_SHIFT_DOWN));
    AddAccelerator(ui::Accelerator(ui::VKEY_F9, ui::EF_CONTROL_DOWN | ui::EF_ALT_DOWN));
    AddAccelerator(ui::Accelerator(ui::VKEY_F9, ui::EF_CONTROL_DOWN | ui::EF_ALT_DOWN | ui::EF_SHIFT_DOWN));
    AddAccelerator(ui::Accelerator(ui::VKEY_F11, ui::EF_NONE));
    for (auto key : {ui::VKEY_F1, ui::VKEY_N, ui::VKEY_T, ui::VKEY_O, ui::VKEY_S,
                     ui::VKEY_W, ui::VKEY_Z, ui::VKEY_Y, ui::VKEY_TAB})
      AddAccelerator(ui::Accelerator(key, ui::EF_CONTROL_DOWN));
    for (auto key : {ui::VKEY_S, ui::VKEY_Z, ui::VKEY_TAB})
      AddAccelerator(ui::Accelerator(key, ui::EF_CONTROL_DOWN | ui::EF_SHIFT_DOWN));
  }
  bool AcceleratorPressed(const ui::Accelerator& key) override { return dispatch_.Run(key); }
 private:
  base::RepeatingCallback<bool(const ui::Accelerator&)> dispatch_;
};
BEGIN_METADATA(WorkspaceRoot)
END_METADATA

class OfficeWindow : public views::WidgetDelegate, public OfficeTabModel, public EditorHost {
 public:
  explicit OfficeWindow(base::OnceClosure quit) : quit_(std::move(quit)) {
    SetHasWindowSizeControls(true);
    SetIcon(OfficeAppIcon(32));
    SetAppIcon(OfficeAppIcon(256));
    auto content = std::make_unique<WorkspaceRoot>(base::BindRepeating(&OfficeWindow::Shortcut, base::Unretained(this)));
    auto* layout = content->SetLayoutManager(std::make_unique<views::BoxLayout>(views::BoxLayout::Orientation::kVertical));
    auto* menubar = content->AddChildView(std::make_unique<views::View>());
    menubar->SetLayoutManager(std::make_unique<views::BoxLayout>(
        views::BoxLayout::Orientation::kHorizontal, gfx::Insets::VH(0, 7), 1));
    SetOfficeToolbarBackground(menubar);
    menubar->GetViewAccessibility().SetRole(ax::mojom::Role::kMenuBar);
    AddMenu(menubar, IDS_CROFFICE_FILE, file_menu_);
    AddMenu(menubar, IDS_CROFFICE_EDIT, edit_menu_);
    AddMenu(menubar, IDS_CROFFICE_VIEW, view_menu_);
    for (int id : {IDS_CROFFICE_NEW, IDS_CROFFICE_OPEN, IDS_CROFFICE_SAVE, IDS_CROFFICE_SAVE_AS}) {
      if (id == IDS_CROFFICE_SAVE) file_menu_.AddSeparator(ui::NORMAL_SEPARATOR);
      file_menu_.AddItemWithStringId(id, id);
    }
    file_menu_.AddSeparator(ui::NORMAL_SEPARATOR);
    for (int id : {IDS_CROFFICE_PRINT_SHEET, IDS_CROFFICE_PRINT_HANDOUTS, IDS_CROFFICE_PRINT_NOTES_PAGE, IDS_CROFFICE_PRINT_NOTES_PAGES})
      file_menu_.AddItemWithStringId(id, id);
    for (int id : {IDS_CROFFICE_UNDO, IDS_CROFFICE_REDO, IDS_APP_CUT, IDS_APP_COPY, IDS_APP_PASTE}) {
      if (id == IDS_APP_CUT) edit_menu_.AddSeparator(ui::NORMAL_SEPARATOR);
      edit_menu_.AddItemWithStringId(id, id);
    }
    edit_menu_.AddSeparator(ui::NORMAL_SEPARATOR);
    edit_menu_.AddCheckItemWithStringId(IDS_CROFFICE_FILL_FORMS, IDS_CROFFICE_FILL_FORMS);
    for (int id : {IDS_CROFFICE_ACCEPT_ONE, IDS_CROFFICE_REJECT_ONE, IDS_CROFFICE_CHART_DATA})
      edit_menu_.AddItemWithStringId(id, id);
    edit_menu_.AddItemWithStringId(IDS_CROFFICE_ACCEPT_FORMATTING, IDS_CROFFICE_ACCEPT_FORMATTING);
    edit_menu_.AddItemWithStringId(IDS_CROFFICE_REJECT_FORMATTING, IDS_CROFFICE_REJECT_FORMATTING);
    for (int id : {IDS_CROFFICE_ACCEPT_PARAGRAPH_FORMAT, IDS_CROFFICE_REJECT_PARAGRAPH_FORMAT,
                   IDS_CROFFICE_ACCEPT_INSERTIONS, IDS_CROFFICE_REJECT_INSERTIONS,
                   IDS_CROFFICE_ACCEPT_DELETIONS, IDS_CROFFICE_REJECT_DELETIONS, IDS_CROFFICE_APPEND_TABLE_ROW})
      edit_menu_.AddItemWithStringId(id, id);
    edit_menu_.AddItemWithStringId(IDS_CROFFICE_WORD_COUNT, IDS_CROFFICE_WORD_COUNT);
    edit_menu_.AddItemWithStringId(IDS_CROFFICE_UPDATE_TOC_PAGES, IDS_CROFFICE_UPDATE_TOC_PAGES);
    edit_menu_.AddItemWithStringId(IDS_CROFFICE_UPDATE_TOC, IDS_CROFFICE_UPDATE_TOC);
    for (int id : {IDS_CROFFICE_RECALCULATE, IDS_CROFFICE_REAPPLY_SORT, IDS_CROFFICE_REFRESH_PIVOT, IDS_CROFFICE_REFRESH_PIVOTS,
                   IDS_CROFFICE_UPDATE_INDEX})
      edit_menu_.AddItemWithStringId(id, id);
    for (int id : {IDS_CROFFICE_ORIGINAL_PREVIEW, IDS_CROFFICE_MARKUP_PREVIEW})
      view_menu_.AddItemWithStringId(id, id);
    for (int id : {IDS_CROFFICE_TOOLBARS, IDS_CROFFICE_NAVIGATION, IDS_CROFFICE_SHOW_CROP_MARKS, IDS_CROFFICE_TAB_GRID, IDS_CROFFICE_FIT_WIDTH})
      view_menu_.AddCheckItemWithStringId(id, id);
    view_menu_.AddItemWithStringId(IDS_CROFFICE_ACTUAL_SIZE, IDS_CROFFICE_ACTUAL_SIZE);
    view_menu_.AddSeparator(ui::NORMAL_SEPARATOR);
    view_menu_.AddItemWithStringId(IDS_CROFFICE_SPEAKER_NOTES, IDS_CROFFICE_SPEAKER_NOTES);
    view_menu_.AddItemWithStringId(IDS_CROFFICE_OUTLINE_VIEW, IDS_CROFFICE_OUTLINE_VIEW);
    view_menu_.AddItemWithStringId(IDS_CROFFICE_SLIDE_SORTER, IDS_CROFFICE_SLIDE_SORTER);
    view_menu_.AddItemWithStringId(IDS_CROFFICE_NOTES_PAGE, IDS_CROFFICE_NOTES_PAGE);
    view_menu_.AddItemWithStringId(IDS_CROFFICE_SLIDE_SHOW, IDS_CROFFICE_SLIDE_SHOW);
    view_menu_.AddCheckItemWithStringId(IDS_CROFFICE_FULLSCREEN, IDS_CROFFICE_FULLSCREEN);

    toolbar_ = content->AddChildView(std::make_unique<views::View>());
    toolbar_->SetLayoutManager(std::make_unique<views::BoxLayout>(
        views::BoxLayout::Orientation::kHorizontal, gfx::Insets::VH(2, 8), 2));
    SetOfficeToolbarBackground(toolbar_);
    toolbar_->GetViewAccessibility().SetRole(ax::mojom::Role::kToolbar);
    Tool(IDS_CROFFICE_NEW);
    Tool(IDS_CROFFICE_OPEN);
    Tool(IDS_CROFFICE_SAVE);
    save_menu_.AddItemWithStringId(IDS_CROFFICE_SAVE, IDS_CROFFICE_SAVE);
    save_menu_.AddItemWithStringId(IDS_CROFFICE_SAVE_AS, IDS_CROFFICE_SAVE_AS);
    ToolMenu(IDS_CROFFICE_SAVE_AS, save_menu_);
    AddToolbarDivider(toolbar_);
    Tool(IDS_APP_CUT);
    Tool(IDS_APP_COPY);
    Tool(IDS_APP_PASTE);
    AddToolbarDivider(toolbar_);
    Tool(IDS_CROFFICE_UNDO);
    Tool(IDS_CROFFICE_REDO);
    table_divider_ = AddToolbarDivider(toolbar_);
    Tool(IDS_CROFFICE_INSERT_TABLE);
    Tool(IDS_CROFFICE_PAGE_SETUP);
    Tool(IDS_CROFFICE_PLAY_FROM_SLIDE);
    slide_menu_.AddItemWithStringId(IDS_CROFFICE_SLIDE_SHOW, IDS_CROFFICE_FROM_BEGINNING);
    ToolMenu(IDS_CROFFICE_SLIDE_SHOW, slide_menu_);
    deck_ = content->AddChildView(std::make_unique<views::View>());
    deck_->SetUseDefaultFillLayout(true);
    layout->SetFlexForView(deck_, 1);
    SetContentsView(std::move(content));
    AddEditor();
  }

  std::vector<MentionDocument> MentionDocuments(const OfficeEditor* except) const override {
    std::vector<MentionDocument> documents;
    for (size_t i = 0; i < TabCount(); ++i) {
      if (Editor(i) == except) continue;
      if (auto info = Editor(i)->MentionInfo()) documents.push_back(std::move(*info));
    }
    return documents;
  }
  std::shared_ptr<const DocumentReference> CaptureMention(const OfficeEditor* except,
      const base::UnguessableToken& id) const override {
    for (size_t i = 0; i < TabCount(); ++i) {
      if (Editor(i) == except) continue;
      auto info = Editor(i)->MentionInfo();
      if (info && info->id == id) return Editor(i)->CaptureMention();
    }
    return {};
  }

  void RecalculateWorkbooks(CalculationScope scope) override {
    if (!Active()->RecalculateSpreadsheet(scope)) return;
    for (size_t i = 0; i < TabCount(); ++i)
      if (i != active_) Editor(i)->RecalculateSpreadsheet(scope);
  }

  void OpenTab(const base::FilePath& path) override {
    if (closing_tab_ || closing_window_) return;
    if (!path.empty()) {
      for (size_t i = 0; i < TabCount(); ++i) {
        if (Editor(i)->path() == path || Editor(i)->save_destination() == path) {
          SelectTab(i);
          return;
        }
      }
    }
    if (!Active()->IsStartPage()) AddEditor();
    Active()->Load(path);
  }

  void OpenDraftTab(WordDraft draft) override {
    if (closing_tab_ || closing_window_) return;
    AddEditor();
    Active()->LoadDraft(std::move(draft));
  }

  bool ScrollWorksheet(const ui::ScrollEvent& event) {
    return deck_ && active_ < TabCount() && Active()->ScrollWorksheet(event);
  }

 private:
  OfficeEditor* Editor(size_t index) const { return static_cast<OfficeEditor*>(deck_->children()[index]); }
  OfficeEditor* Active() const { return Editor(active_); }
  size_t TabCount() const override { return deck_->children().size(); }
  size_t ActiveTab() const override { return active_; }
  std::u16string TabTitle(size_t index) const override { return Editor(index)->TabTitle(); }
  const ui::ImageModel& TabIcon(size_t index) const override { return Editor(index)->icon(); }
  bool PathInUse(const OfficeEditor* except, const base::FilePath& path) const override {
    for (size_t i = 0; i < TabCount(); ++i) {
      const auto* editor = Editor(i);
      if (editor != except && (editor->path() == path || editor->save_destination() == path)) return true;
    }
    return false;
  }
  void AddEditor() {
    const size_t index = TabCount();
    auto editor = CreateOfficeEditor(*this);
    editor->SetVisible(false);
    deck_->AddChildView(std::move(editor));
    if (index) Activate(index);
    else {
      active_ = 0;
      Active()->SetToolsVisible(tools_visible_);
      Active()->EnterTab();
      EditorChanged(Active());
    }
  }
  void SelectTab(size_t index) override {
    if (!closing_tab_ && !closing_window_) Activate(index);
  }
  void Activate(size_t index) {
    if (index >= TabCount() || active_ == index) return;
    Active()->LeaveTab();
    active_ = index;
    Active()->SetToolsVisible(tools_visible_);
    Active()->EnterTab();
    EditorChanged(Active());
  }
  void EditorChanged(OfficeEditor* editor) override {
    if (!deck_ || active_ >= TabCount() || editor->parent() != deck_) return;
    if (editor == Active()) {
      auto title = editor->TabTitle();
      if (title != u"crOffice") title += u" — crOffice";
      if (GetWindowTitle() != title) SetTitle(title);
      table_divider_->SetVisible(editor->IsWordDocument() || editor->IsSlideDocument());
      tools_.at(IDS_CROFFICE_PAGE_SETUP)->SetVisible(editor->IsWordDocument());
      tools_.at(IDS_CROFFICE_PLAY_FROM_SLIDE)->SetVisible(editor->IsSlideDocument());
      auto* slide_menu = menu_buttons_.at(IDS_CROFFICE_SLIDE_SHOW).get();
      slide_menu->SetVisible(editor->IsSlideDocument());
      slide_menu->SetEnabled(IsCommandIdEnabled(IDS_CROFFICE_SLIDE_SHOW));
      tools_.at(IDS_CROFFICE_INSERT_TABLE)->SetVisible(editor->IsWordDocument());
      for (const auto& [id, tool] : tools_) tool->SetEnabled(IsCommandIdEnabled(id));
      menu_buttons_.at(IDS_CROFFICE_SAVE_AS)->SetEnabled(IsCommandIdEnabled(IDS_CROFFICE_SAVE_AS));
    }
    if (refresh_frame_) refresh_frame_.Run();
  }

  void CloseTab(size_t index) override {
    if (closing_tab_ || closing_window_ || index >= TabCount()) return;
    Activate(index);
    closing_tab_ = Active();
    ResumeClose();
  }
  void ResumeClose() override {
    // A button, a native file picker or a save callback may still be on stack.
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&OfficeWindow::ContinueClose, weak_.GetWeakPtr()));
  }
  void ContinueClose() {
    if (closing_window_) {
      GetWidget()->Close();
      return;
    }
    if (!closing_tab_ || !closing_tab_->CanClose()) return;
    const size_t index = active_;
    const bool was_start = closing_tab_->IsStartPage();
    closing_tab_ = nullptr;
    if (TabCount() == 1 && was_start) {
      GetWidget()->Close();
      return;
    }
    auto removed = deck_->RemoveChildViewT(Editor(index));
    if (!TabCount()) {
      AddEditor();
    } else {
      active_ = std::min(index, TabCount() - 1);
      Active()->SetToolsVisible(tools_visible_);
      Active()->EnterTab();
      EditorChanged(Active());
    }
  }
  void CancelClose() override {
    closing_window_ = false;
    closing_tab_ = nullptr;
    for (size_t i = 0; i < TabCount(); ++i) Editor(i)->ResetClose();
    EditorChanged(Active());
  }
  bool OnCloseRequested(views::Widget::ClosedReason) override {
    closing_tab_ = nullptr;
    closing_window_ = true;
    for (size_t i = 0; i < TabCount(); ++i) {
      if (!Editor(i)->CanClose()) {
        Activate(i);
        EditorChanged(Active());
        return false;
      }
    }
    return true;
  }
  void WindowClosing() override {
    weak_.InvalidateWeakPtrs();
    refresh_frame_.Reset();
    closing_tab_ = nullptr;
    tools_.clear();
    menu_buttons_.clear();
    table_divider_ = nullptr;
    toolbar_ = nullptr;
    deck_ = nullptr;
    std::move(quit_).Run();
  }

  std::unique_ptr<views::FrameView> CreateFrameView(views::Widget* widget) override {
    return CreateOfficeFrame(widget, this, refresh_frame_);
  }
  void ToolMenu(int id, ui::SimpleMenuModel& model) {
    menu_buttons_[id] = AddToolbarMenuArrow(toolbar_, id, base::BindRepeating(
        &OfficeWindow::ShowMenu, weak_.GetWeakPtr(), id, base::Unretained(&model)));
  }
  void Tool(int id) {
    auto* button = AddOfficeAction(toolbar_, id,
        base::BindRepeating(&OfficeWindow::ExecuteCommand, weak_.GetWeakPtr(), id, 0));
    ui::Accelerator key;
    if (GetAcceleratorForCommandId(id, &key)) {
      auto name = gfx::RemoveAccelerator(l10n_util::GetStringUTF16(id));
      button->SetTooltipText(name + u" (" + key.GetShortcutText() + u")");
    }
    tools_[id] = button;
  }
  bool IsCommandIdEnabled(int id) const override {
    if (id == IDS_CROFFICE_FULLSCREEN || id == IDS_CROFFICE_TOOLBARS) return true;
    if ((closing_tab_ || closing_window_) && (id == IDS_CROFFICE_NEW || id == IDS_CROFFICE_OPEN)) return false;
    return Active()->IsCommandIdEnabled(id);
  }
  bool IsCommandIdChecked(int id) const override {
    return (id == IDS_CROFFICE_FULLSCREEN && GetWidget()->IsFullscreen()) ||
           (id == IDS_CROFFICE_TOOLBARS && tools_visible_) || Active()->IsViewCommandChecked(id);
  }
  void ExecuteCommand(int id, int) override {
    if (id == IDS_CROFFICE_FULLSCREEN) {
      GetWidget()->SetFullscreen(!GetWidget()->IsFullscreen());
    } else if (id == IDS_CROFFICE_TOOLBARS) {
      tools_visible_ = !tools_visible_;
      toolbar_->SetVisible(tools_visible_);
      Active()->SetToolsVisible(tools_visible_);
    } else if (IsCommandIdEnabled(id) || id == IDS_CROFFICE_SAVE) {
      Active()->ExecuteCommand(id);
    }
  }
  bool GetAcceleratorForCommandId(int id, ui::Accelerator* key) const override {
    switch (id) {
      case IDS_CROFFICE_SLIDE_SHOW: *key = ui::Accelerator(ui::VKEY_F5, ui::EF_NONE); break;
      case IDS_APP_CUT: *key = ui::Accelerator(ui::VKEY_X, ui::EF_CONTROL_DOWN); break;
      case IDS_APP_COPY: *key = ui::Accelerator(ui::VKEY_C, ui::EF_CONTROL_DOWN); break;
      case IDS_APP_PASTE: *key = ui::Accelerator(ui::VKEY_V, ui::EF_CONTROL_DOWN); break;
      case IDS_CROFFICE_UNDO: *key = ui::Accelerator(ui::VKEY_Z, ui::EF_CONTROL_DOWN); break;
      case IDS_CROFFICE_REDO: *key = ui::Accelerator(ui::VKEY_Y, ui::EF_CONTROL_DOWN); break;
      case IDS_CROFFICE_OPEN: *key = ui::Accelerator(ui::VKEY_O, ui::EF_CONTROL_DOWN); break;
      case IDS_CROFFICE_NEW: *key = ui::Accelerator(ui::VKEY_N, ui::EF_CONTROL_DOWN); break;
      case IDS_CROFFICE_SAVE: *key = ui::Accelerator(ui::VKEY_S, ui::EF_CONTROL_DOWN); break;
      case IDS_CROFFICE_SAVE_AS: *key = ui::Accelerator(ui::VKEY_S, ui::EF_CONTROL_DOWN | ui::EF_SHIFT_DOWN); break;
      case IDS_CROFFICE_TOOLBARS: *key = ui::Accelerator(ui::VKEY_F1, ui::EF_CONTROL_DOWN); break;
      case IDS_CROFFICE_RECALCULATE: *key = ui::Accelerator(ui::VKEY_F9, ui::EF_NONE); break;
      case IDS_CROFFICE_FULLSCREEN: *key = ui::Accelerator(ui::VKEY_F11, ui::EF_NONE); break;
      default: return false;
    }
    return true;
  }
  bool Shortcut(const ui::Accelerator& key) {
    switch (key.key_code()) {
      case ui::VKEY_F9:
        if (key.IsCtrlDown() && key.IsAltDown()) {
          if (Active()->IsWordDocument() || !IsCommandIdEnabled(IDS_CROFFICE_RECALCULATE)) return false;
          RecalculateWorkbooks(key.IsShiftDown() ? CalculationScope::kRebuildWorkbook : CalculationScope::kFullWorkbook);
          return true;
        }
        if (key.IsShiftDown()) return Active()->RecalculateSpreadsheet(CalculationScope::kSheet);
        if (!IsCommandIdEnabled(IDS_CROFFICE_RECALCULATE)) return false;
        ExecuteCommand(IDS_CROFFICE_RECALCULATE, 0);
        break;
      case ui::VKEY_F11: ExecuteCommand(IDS_CROFFICE_FULLSCREEN, 0); break;
      case ui::VKEY_F1: ExecuteCommand(IDS_CROFFICE_TOOLBARS, 0); break;
      case ui::VKEY_O: ExecuteCommand(IDS_CROFFICE_OPEN, 0); break;
      case ui::VKEY_N:
      case ui::VKEY_T: ExecuteCommand(IDS_CROFFICE_NEW, 0); break;
      case ui::VKEY_S: ExecuteCommand(key.IsShiftDown() ? IDS_CROFFICE_SAVE_AS : IDS_CROFFICE_SAVE, 0); break;
      case ui::VKEY_Z: ExecuteCommand(key.IsShiftDown() ? IDS_CROFFICE_REDO : IDS_CROFFICE_UNDO, 0); break;
      case ui::VKEY_Y: ExecuteCommand(IDS_CROFFICE_REDO, 0); break;
      case ui::VKEY_W: CloseTab(active_); break;
      case ui::VKEY_TAB: SelectTab((active_ + (key.IsShiftDown() ? TabCount() - 1 : 1)) % TabCount()); break;
      default: return false;
    }
    return true;
  }
  void AddMenu(views::View* bar, int id, ui::SimpleMenuModel& model) {
    auto* button = bar->AddChildView(std::make_unique<views::MenuButton>(
        base::BindRepeating(&OfficeWindow::ShowMenu, weak_.GetWeakPtr(), id, base::Unretained(&model)),
        l10n_util::GetStringUTF16(id)));
    button->SetBorder(views::CreateEmptyBorder(gfx::Insets::VH(4, 8)));
    ConfigureOfficeToolbarButton(button, /*circular=*/false);
    menu_buttons_[id] = button;
  }
  void ShowMenu(int id, ui::SimpleMenuModel* model, const ui::Event& event) {
    if (runner_ && runner_->IsRunning()) return;
    auto* button = menu_buttons_.at(id).get();
    runner_ = std::make_unique<views::MenuRunner>(model, views::MenuRunner::HAS_MNEMONICS);
    runner_->RunMenuAt(GetWidget(), button->button_controller(), button->GetBoundsInScreen(),
                       views::MenuAnchorPosition::kTopLeft, ui::GetMenuSourceTypeForEvent(event));
  }

  base::OnceClosure quit_;
  base::RepeatingClosure refresh_frame_;
  raw_ptr<views::View> table_divider_, toolbar_, deck_ = nullptr;
  std::map<int, raw_ptr<views::MenuButton>> menu_buttons_;
  std::map<int, raw_ptr<views::ImageButton>> tools_;
  ui::SimpleMenuModel file_menu_{this}, edit_menu_{this}, view_menu_{this}, save_menu_{this}, slide_menu_{this};
  std::unique_ptr<views::MenuRunner> runner_;
  size_t active_ = 0;
  bool tools_visible_ = true;
  bool closing_window_ = false;
  raw_ptr<OfficeEditor> closing_tab_ = nullptr;
  base::WeakPtrFactory<OfficeWindow> weak_{this};
};

// Consume precise worksheet deltas before the desktop widget's wheel fallback.
class OfficeWidget : public views::Widget {
 public:
  explicit OfficeWidget(OfficeWindow& office) : office_(office) {}
  void OnScrollEvent(ui::ScrollEvent* event) override {
    if (office_->ScrollWorksheet(*event)) {
      event->SetHandled();
      return;
    }
    views::Widget::OnScrollEvent(event);
  }

 private:
  const raw_ref<OfficeWindow> office_;
};
}  // namespace

void RunOfficeWindow() {
  base::RunLoop loop(base::RunLoop::Type::kNestableTasksAllowed);
  OfficeWindow delegate(loop.QuitClosure());
  OfficeWidget window(delegate);
  views::Widget::InitParams params(views::Widget::InitParams::CLIENT_OWNS_WIDGET,
                                   views::Widget::InitParams::TYPE_WINDOW);
  params.delegate = &delegate;
  params.remove_standard_frame = true;
  params.opacity = views::Widget::InitParams::WindowOpacity::kTranslucent;
  params.rounded_corners = gfx::RoundedCornersF(kOfficeWindowCornerRadius, kOfficeWindowCornerRadius, 0, 0);
  params.shadow_type = views::Widget::InitParams::ShadowType::kNone;
  params.name = "crOffice";
  params.wm_class_name = "crOffice";
  params.wm_class_class = "crOffice";
  params.wayland_app_id = "crOffice";
  window.Init(std::move(params));
  window.CenterWindow(gfx::Size(1060, 740));
  window.Show();
  for (const auto& arg : base::CommandLine::ForCurrentProcess()->GetArgs()) {
    const base::FilePath path(arg);
    delegate.OpenTab(base::MakeAbsoluteFilePathNoResolveSymbolicLinks(path).value_or(path));
  }
  loop.Run();
}
}  // namespace croffice
