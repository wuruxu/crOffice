#ifndef CROFFICE_WORD_PAGE_PREVIEWS_H_
#define CROFFICE_WORD_PAGE_PREVIEWS_H_

#include <map>
#include <memory>
#include <optional>

#include "base/callback_list.h"
#include "base/functional/callback.h"
#include "base/timer/timer.h"
#include "ui/views/controls/scroll_view.h"

namespace croffice {

class WordPagePreviews : public views::ScrollView {
  METADATA_HEADER(WordPagePreviews, views::ScrollView)
 public:
  // Render returns a read-only page sized in unscaled paper coordinates.
  using Render = base::RepeatingCallback<std::unique_ptr<views::View>(size_t)>;
  WordPagePreviews(Render render, base::RepeatingCallback<void(size_t)> jump);
  ~WordPagePreviews() override;

  void Update(size_t count, size_t page);
  void InvalidatePages();
  void Reset();

 private:
  class PageButton;
  void Schedule();
  void Refresh();
  void ClearRows();
  bool OnKeyPressed(const ui::KeyEvent& event) override;
  void VisibilityChanged(views::View* starting_from, bool visible) override;

  Render render_;
  base::RepeatingCallback<void(size_t)> jump_;
  std::map<size_t, raw_ptr<PageButton>> rows_;
  size_t count_ = 0;
  std::optional<size_t> selected_;
  bool reveal_ = false;
  const int row_height_;
  base::CallbackListSubscription scrolled_;
  base::OneShotTimer refresh_;
};

}  // namespace croffice

#endif  // CROFFICE_WORD_PAGE_PREVIEWS_H_
