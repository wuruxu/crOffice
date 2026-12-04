#ifndef CROFFICE_CODEX_PANEL_H_
#define CROFFICE_CODEX_PANEL_H_

#include <optional>
#include <string_view>

#include "base/functional/callback.h"
#include "base/memory/raw_ptr.h"
#include "ui/views/controls/resize_area_delegate.h"
#include "ui/views/view.h"

namespace views {
class Button;
class ScrollView;
class Textarea;
}

namespace croffice {

enum class CodexReplyState { kInterpreting, kApplying, kSuccess, kNeutral, kNeedsDetail, kError };
class CodexReplyLabel;

class CodexPanel : public views::View, public views::ResizeAreaDelegate {
  METADATA_HEADER(CodexPanel, views::View)
 public:
  CodexPanel(base::RepeatingClosure send, base::RepeatingClosure fresh, base::RepeatingClosure close);
  ~CodexPanel() override;
  views::Textarea* input() const { return input_; }
  bool CanSend() const;
  void EditInputHistory(bool redo);
  bool pending() const { return pending_id_ != 0; }
  void SetAvailableWidth(int width);
  void SetActionsEnabled(bool ready, bool has_thread);
  void Reset();
  void SetEditReview(std::u16string_view summary, base::RepeatingClosure show_last);
  void ClearEditReview();
  void Begin(int id, std::u16string_view instruction);
  void SetResult(int id, std::u16string_view text, CodexReplyState state);
  void OnResize(int amount, bool done) override;

 private:
  void AddMessage(bool user, std::u16string_view text);

  raw_ptr<views::Button> fresh_;
  raw_ptr<views::ScrollView> scroll_;
  raw_ptr<views::View> history_;
  raw_ptr<views::Textarea> input_;
  raw_ptr<views::Button> send_;
  raw_ptr<CodexReplyLabel> response_ = nullptr;
  raw_ptr<views::View> review_ = nullptr;
  int pending_id_ = 0;
  int requested_width_ = 360;
  int available_width_ = 0;
  std::optional<int> drag_width_;
  bool reveal_latest_ = false;
};

}  // namespace croffice
#endif
