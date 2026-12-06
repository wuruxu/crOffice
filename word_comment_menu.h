#ifndef CROFFICE_WORD_COMMENT_MENU_H_
#define CROFFICE_WORD_COMMENT_MENU_H_

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "crOffice/office_document.h"
#include "ui/menus/simple_menu_model.h"
#include "ui/views/view_tracker.h"

namespace ui { class Event; }

namespace views {
class BubbleDialogDelegate;
class ImageButton;
class MenuRunner;
class Widget;
}

namespace croffice {

// One menu per card. Reply buttons address entries in its immutable thread snapshot.
class WordCommentMenu : public ui::SimpleMenuModel::Delegate {
 public:
  using Commit = base::RepeatingCallback<void(DocumentEdits)>;
  WordCommentMenu(std::shared_ptr<const WordCommentThread> thread, base::RepeatingCallback<bool()> writable,
                  Commit commit, base::RepeatingCallback<void(bool)> edit_text, base::RepeatingClosure select, base::RepeatingClosure expand);
  ~WordCommentMenu() override;
  std::unique_ptr<views::ImageButton> MakeButton(size_t index);
  void SetPreviewState(bool clipped, bool expanded);

 private:
  void Open(size_t index, views::View* anchor, const ui::Event& event);
  bool IsCommandIdChecked(int command) const override;
  bool IsCommandIdEnabled(int command) const override;
  void ExecuteCommand(int command, int flags) override;
  void OpenPalette();
  void ClosePalette();

  std::shared_ptr<const WordCommentThread> thread_;
  base::RepeatingCallback<bool()> writable_;
  Commit commit_;
  base::RepeatingCallback<void(bool)> edit_text_;
  base::RepeatingClosure select_, expand_;
  size_t index_ = 0;
  bool clipped_ = false, expanded_ = false, bold_ = false;
  std::optional<uint32_t> rgb_;
  views::ViewTracker anchor_;
  ui::SimpleMenuModel edit_{this}, copy_{this}, menu_{this};
  std::unique_ptr<views::MenuRunner> runner_;
  std::unique_ptr<views::BubbleDialogDelegate> palette_;
  std::unique_ptr<views::Widget> popup_;
  base::WeakPtrFactory<WordCommentMenu> weak_{this};
};

}  // namespace croffice
#endif  // CROFFICE_WORD_COMMENT_MENU_H_
