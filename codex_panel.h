#ifndef CROFFICE_CODEX_PANEL_H_
#define CROFFICE_CODEX_PANEL_H_

#include <vector>
#include <memory>
#include <optional>
#include <variant>
#include <string>
#include <string_view>
#include <utility>

#include "base/functional/callback.h"
#include "base/callback_list.h"
#include "crOffice/office_editor.h"
#include "crOffice/document_object_mention.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "ui/views/controls/resize_area_delegate.h"
#include "ui/views/view.h"

namespace views {
class Button;
class ScrollView;
class Textarea;
}

namespace croffice {

struct PackageData;
struct OfficeCodexOptions;

enum class CodexReplyState { kInterpreting, kApplying, kSuccess, kNeutral, kNeedsDetail, kError };
class CodexReplyLabel;
class CodexModelBadge;

class CodexPanel : public views::View, public views::ResizeAreaDelegate {
  METADATA_HEADER(CodexPanel, views::View)
 public:
  using MentionList = base::RepeatingCallback<std::vector<MentionDocument>()>;
  struct ObjectTarget {
    base::UnguessableToken document;
    std::weak_ptr<const PackageData> snapshot;
    uint64_t revision;
    size_t section;
    size_t page;
    DocumentObjectMention object;
    std::u16string label;
  };
  struct Candidate {
    std::variant<base::UnguessableToken, ObjectTarget> target;
    std::u16string name, detail;
    ui::ImageModel icon;
  };
  using ObjectList = base::RepeatingCallback<std::optional<std::vector<Candidate>>()>;
  using PreviewObject = base::RepeatingCallback<void(std::optional<ObjectTarget>)>;
  CodexPanel(base::RepeatingClosure send, base::RepeatingClosure fresh, base::RepeatingClosure close, MentionList documents,
             ObjectList objects, PreviewObject preview);
  std::optional<base::UnguessableToken> MentionId();
  std::vector<ObjectTarget> MentionedObjects() const;
  void RefreshObjectCandidates();
  ~CodexPanel() override;
  views::Textarea* input() const { return input_; }
  bool CanSend() const;
  bool pending() const { return pending_id_ != 0; }
  bool is_open() const { return open_; }
  void SetOpen(bool open, bool animate);
  void SetAvailableWidth(int width);
  void SetActionsEnabled(bool ready, bool has_thread);
  void SetModelOptions(OfficeCodexOptions options);
  void Reset();
  void SetEditReview(std::u16string_view summary, base::RepeatingClosure show_last);
  void ClearEditReview();
  void ShowInputError(std::u16string_view text, CodexReplyState state);
  base::WeakPtr<CodexPanel> GetWeakPtr() { return weak_.GetWeakPtr(); }
  void ShowToolActivity(int id, int label, std::string detail, bool completed);
  void Begin(int id, std::u16string_view instruction);
  void SetResult(int id, std::u16string_view text, CodexReplyState state);
  void ShowChoices(int id, std::u16string text, bool can_apply, base::RepeatingClosure apply,
                   base::RepeatingClosure choose, base::RepeatingClosure cancel);
  void OnResize(int amount, bool done) override;

 private:
  void OnBoundsChanged(const gfx::Rect& previous) override;
  void VisibilityChanged(views::View* starting_from, bool is_visible) override;
  int ApplyInputHeight(int requested);
  void ResizeInput(int amount, bool done);
  void ResetInputHeight();
  void UpdateMentions();
  bool MentionKey(const ui::KeyEvent& event);
  void ChooseMention(size_t index);
  void HighlightMention();
  void HideMentions();
  void TrackMentionEdits(const std::u16string& text);
  struct Mention {
    decltype(Candidate::target) target;
    size_t start;
    std::u16string token;
  };
  struct Slot {
    std::optional<Mention> bound, detached;
    std::u16string detached_input;
  };
  MentionList documents_;
  ObjectList objects_;
  PreviewObject preview_;
  raw_ptr<views::ScrollView> mention_menu_;
  raw_ptr<views::View> mention_rows_;
  std::optional<std::vector<Candidate>> object_choices_;
  std::vector<Candidate> candidates_;
  std::vector<Slot> mentions_{1};  // First slot is the source document.
  size_t query_slot_ = 0;
  std::optional<std::pair<std::u16string, size_t>> dismissed_;
  std::u16string previous_input_;
  size_t query_start_ = 0, selected_mention_ = 0;
  std::optional<size_t> highlighted_;
  bool choosing_mention_ = false;
  void AddMessage(bool user, std::u16string_view text);
  void OnModelPreferencesChanged();
  void ResolveHeaderDefaults();

  raw_ptr<CodexModelBadge> model_badge_;
  bool refresh_options_after_turn_ = false;
  bool needs_model_defaults_ = true;
  base::CallbackListSubscription model_subscription_;
  raw_ptr<views::Button> fresh_;
  raw_ptr<views::ScrollView> scroll_;
  raw_ptr<views::View> history_;
  raw_ptr<views::Textarea> input_ = nullptr;
  raw_ptr<views::Button> send_;
  raw_ptr<CodexReplyLabel> response_ = nullptr;
  raw_ptr<views::View> choices_ = nullptr;
  raw_ptr<views::View> review_ = nullptr;
  int pending_id_ = 0;
  int requested_width_ = 360;
  int available_width_ = 0;
  std::optional<int> drag_width_;
  std::optional<int> input_drag_start_;
  bool reveal_latest_ = false;
  bool open_ = false;
  base::WeakPtrFactory<CodexPanel> model_lookup_{this};
  base::WeakPtrFactory<CodexPanel> weak_{this};
};

}  // namespace croffice
#endif
