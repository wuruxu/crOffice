#include "crOffice/word_comment_menu.h"

#include <algorithm>
#include <string_view>
#include <utility>

#include "base/functional/bind.h"
#include "base/task/bind_post_task.h"
#include "crOffice/grit/croffice_strings.h"
#include "libcr/color_palette_view.h"
#include "ui/base/clipboard/scoped_clipboard_writer.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/menu_source_utils.h"
#include "ui/strings/grit/ui_strings.h"
#include "ui/views/accessibility/view_accessibility.h"
#include "ui/views/bubble/bubble_dialog_delegate_view.h"
#include "ui/views/controls/button/image_button.h"
#include "ui/views/controls/button/image_button_factory.h"
#include "ui/views/controls/menu/menu_runner.h"
#include "ui/views/vector_icons.h"
#include "ui/views/widget/widget.h"

namespace croffice {
using l10n_util::GetStringUTF16;

WordCommentMenu::WordCommentMenu(std::shared_ptr<const WordCommentThread> thread, base::RepeatingCallback<bool()> writable,
                                 Commit commit, base::RepeatingCallback<void(bool)> edit_text, base::RepeatingClosure select, base::RepeatingClosure expand)
    : thread_(std::move(thread)), writable_(std::move(writable)), commit_(std::move(commit)),
      edit_text_(std::move(edit_text)), select_(std::move(select)), expand_(std::move(expand)) {
  const auto& note = thread_->front();
  // Paragraph separators have no character formatting.
  size_t offset = 0;
  bool seen = false, all_bold = true, uniform_color = true;
  auto include = [&](size_t end, bool bold, std::optional<uint32_t> color) {
    end = std::min(end, note.text.size());
    if (end > offset && std::u16string_view(note.text).substr(offset, end - offset).find_first_not_of(u"\r\n") != std::u16string_view::npos) {
      if (!seen) rgb_ = color;
      seen = true;
      all_bold &= bold;
      uniform_color &= rgb_ == color;
    }
    offset = std::max(offset, end);
  };
  for (const auto& span : note.styles) {
    include(span.range.start(), false, {});
    include(span.range.end(), span.bold, span.rgb);
  }
  include(note.text.size(), false, {});
  bold_ = seen && all_bold;
  if (!uniform_color) rgb_.reset();
}

WordCommentMenu::~WordCommentMenu() = default;

std::unique_ptr<views::ImageButton> WordCommentMenu::MakeButton(size_t index) {
  auto button = views::CreateVectorImageButtonWithNativeTheme({}, views::kMoreHorizIcon, 16);
  button->SetCallback(base::BindRepeating(&WordCommentMenu::Open, weak_.GetWeakPtr(), index, base::Unretained(button.get())));
  const auto name = GetStringUTF16(IDS_CROFFICE_COMMENT_ACTIONS);
  button->SetTooltipText(name);
  button->GetViewAccessibility().SetName(name);
  button->GetViewAccessibility().SetHasPopup(ax::mojom::HasPopup::kMenu);
  button->SetFocusBehavior(views::View::FocusBehavior::ALWAYS);
  return button;
}

void WordCommentMenu::SetPreviewState(bool clipped, bool expanded) {
  clipped_ = clipped;
  expanded_ = expanded;
}

void WordCommentMenu::Open(size_t index, views::View* anchor, const ui::Event& event) {
  if (index >= thread_->size() || (runner_ && runner_->IsRunning()) || popup_) return;
  select_.Run();
  runner_.reset();
  menu_.Clear();
  edit_.Clear();
  copy_.Clear();
  index_ = index;
  anchor_.SetView(anchor);
  auto add = [](ui::SimpleMenuModel& model, int id) { model.AddItemWithStringId(id, id); };
  if (index_) {
    add(menu_, IDS_CROFFICE_COPY_REPLY);
    menu_.AddSeparator(ui::NORMAL_SEPARATOR);
    add(menu_, IDS_CROFFICE_DELETE_REPLY);
  } else {
    if (expanded_ || clipped_) add(menu_, expanded_ ? IDS_CROFFICE_COLLAPSE_COMMENT : IDS_CROFFICE_EXPAND_COMMENT);
    add(edit_, IDS_CROFFICE_EDIT_COMMENT_TEXT);
    add(edit_, IDS_CROFFICE_EDIT_COMMENT_AUTHOR);
    edit_.AddSeparator(ui::NORMAL_SEPARATOR);
    edit_.AddCheckItemWithStringId(IDS_CROFFICE_BOLD, IDS_CROFFICE_BOLD);
    add(edit_, IDS_CROFFICE_COMMENT_TEXT_COLOR);
    menu_.AddSubMenuWithStringId(IDS_CROFFICE_EDIT_COMMENT, IDS_CROFFICE_EDIT_COMMENT, &edit_);
    add(copy_, IDS_CROFFICE_COPY_COMMENT);
    add(copy_, IDS_CROFFICE_COPY_THREAD);
    menu_.AddSubMenuWithStringId(IDS_APP_COPY, IDS_APP_COPY, &copy_);
    add(menu_, thread_->front().resolved ? IDS_CROFFICE_REOPEN_COMMENT : IDS_CROFFICE_RESOLVE_COMMENT);
    menu_.AddSeparator(ui::NORMAL_SEPARATOR);
    add(menu_, thread_->size() > 1 ? IDS_CROFFICE_DELETE_THREAD : IDS_CROFFICE_DELETE_COMMENT);
  }
  runner_ = std::make_unique<views::MenuRunner>(&menu_, views::MenuRunner::COMBOBOX);
  runner_->RunMenuAt(anchor->GetWidget(), nullptr, anchor->GetBoundsInScreen(), views::MenuAnchorPosition::kTopLeft,
                     ui::GetMenuSourceTypeForEvent(event));
}

bool WordCommentMenu::IsCommandIdChecked(int command) const {
  return command == IDS_CROFFICE_BOLD && bold_;
}

bool WordCommentMenu::IsCommandIdEnabled(int command) const {
  switch (command) {
    case IDS_APP_COPY: case IDS_CROFFICE_COPY_REPLY: case IDS_CROFFICE_COPY_COMMENT: case IDS_CROFFICE_COPY_THREAD:
    case IDS_CROFFICE_COLLAPSE_COMMENT: case IDS_CROFFICE_EXPAND_COMMENT:
      return true;
    case IDS_CROFFICE_REOPEN_COMMENT: case IDS_CROFFICE_RESOLVE_COMMENT:
      return thread_->front().can_resolve && writable_.Run();
    case IDS_CROFFICE_DELETE_REPLY:
      if (!index_ || (index_ + 1 < thread_->size() && (*thread_)[index_ + 1].depth > (*thread_)[index_].depth)) return false;
      [[fallthrough]];
    default:
      return thread_->front().can_set_author && writable_.Run();
  }
}

void WordCommentMenu::ExecuteCommand(int command, int flags) {
  if (!IsCommandIdEnabled(command)) return;
  const auto& root = thread_->front();
  DocumentEdits action;
  switch (command) {
    case IDS_CROFFICE_COLLAPSE_COMMENT: case IDS_CROFFICE_EXPAND_COMMENT:
      expand_.Run();
      return;
    case IDS_CROFFICE_COPY_REPLY: case IDS_CROFFICE_COPY_COMMENT:
      ui::ScopedClipboardWriter(ui::ClipboardBuffer::kCopyPaste).WriteText((*thread_)[index_].text);
      return;
    case IDS_CROFFICE_COPY_THREAD: {
      std::u16string text;
      for (const auto& note : *thread_) {
        if (!text.empty()) text += u"\n\n";
        if (!note.author.empty()) text += note.author + u"\n";
        text += note.text;
      }
      ui::ScopedClipboardWriter(ui::ClipboardBuffer::kCopyPaste).WriteText(text);
      return;
    }
    case IDS_CROFFICE_EDIT_COMMENT_TEXT: case IDS_CROFFICE_EDIT_COMMENT_AUTHOR:
      edit_text_.Run(command == IDS_CROFFICE_EDIT_COMMENT_AUTHOR);
      return;
    case IDS_CROFFICE_BOLD: action.comment_edits[root.comment_id].bold = !bold_; break;
    case IDS_CROFFICE_COMMENT_TEXT_COLOR: OpenPalette(); return;
    case IDS_CROFFICE_REOPEN_COMMENT: case IDS_CROFFICE_RESOLVE_COMMENT:
      action.comment_resolutions[root.paragraph_id] = !root.resolved;
      break;
    case IDS_CROFFICE_DELETE_COMMENT: case IDS_CROFFICE_DELETE_THREAD:
      action.comment_edits[root.comment_id].remove = true;
      break;
    case IDS_CROFFICE_DELETE_REPLY:
      action.comment_edits[root.comment_id].deleted_replies.insert((*thread_)[index_].comment_id);
      break;
    default: return;
  }
  commit_.Run(std::move(action));
}

void WordCommentMenu::OpenPalette() {
  if (!anchor_.view() || popup_) return;
  libcr::PaletteGroup standard{GetStringUTF16(IDS_CROFFICE_STANDARD_COLORS), {}};
  for (uint32_t rgb : {0xffffff, 0xc00000, 0xff0000, 0xffc000, 0xffff00, 0x92d050, 0x00b050, 0x00b0f0, 0x0070c0, 0x002060, 0x7030a0})
    standard.colors.push_back({SK_ColorBLACK | rgb});
  std::optional<libcr::PaletteColor> current;
  if (rgb_ && *rgb_) current.emplace(SK_ColorBLACK | *rgb_);
  palette_ = libcr::CreateColorPalette(anchor_.view(), GetStringUTF16(IDS_CROFFICE_COMMENT_TEXT_COLOR), {standard},
      {GetStringUTF16(IDS_CROFFICE_COMMENT_BLACK), SK_ColorBLACK}, GetStringUTF16(IDS_CROFFICE_MORE_COLORS), current, current,
      base::BindRepeating([](base::WeakPtr<WordCommentMenu> self, std::optional<libcr::PaletteColor> pick) {
        if (!self || !self->writable_.Run()) return;
        DocumentEdits action;
        action.comment_edits[self->thread_->front().comment_id].rgb = pick ? pick->rgb & 0xffffff : 0;
        self->commit_.Run(std::move(action));
      }, weak_.GetWeakPtr()));
  popup_ = views::BubbleDialogDelegate::CreateBubble(palette_.get(), base::BindPostTaskToCurrentDefault(base::BindOnce(
      [](base::WeakPtr<WordCommentMenu> self, views::Widget::ClosedReason) { if (self) self->ClosePalette(); }, weak_.GetWeakPtr())));
  popup_->Show();
}

void WordCommentMenu::ClosePalette() {
  popup_.reset();
  palette_.reset();
}
}  // namespace croffice
