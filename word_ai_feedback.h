#ifndef CROFFICE_WORD_AI_FEEDBACK_H_
#define CROFFICE_WORD_AI_FEEDBACK_H_

#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "base/containers/span.h"
#include "base/functional/callback.h"
#include "base/timer/timer.h"
#include "ui/views/view.h"

namespace croffice {
class OfficeDocument;

// Compare logical table rows before resolving the changes to laid-out page pieces.
// A script may insert a row by shifting cell text and appending at the bottom.
struct WordFeedbackCell {
  size_t block;
  int column;
  size_t text, format;
  bool inserted;
};
using WordFeedbackRows = std::vector<std::vector<WordFeedbackCell>>;

WordFeedbackRows CaptureWordFeedback(const OfficeDocument& doc, base::span<const size_t> blocks,
                                     const std::set<std::pair<size_t, int>>& inserted);

struct WordFeedbackChange {
  enum Kind { kNewRow, kCell, kParagraph };
  Kind kind;
  std::vector<size_t> blocks;
};
std::vector<WordFeedbackChange> CompareWordFeedback(const WordFeedbackRows& before,
                                                    const WordFeedbackRows& after,
                                                    std::optional<size_t>& caret);

class WordAiFeedback : public views::View {
  METADATA_HEADER(WordAiFeedback, views::View)
 public:
  explicit WordAiFeedback(base::RepeatingClosure interrupt);
  ~WordAiFeedback() override;
  using Target = std::vector<gfx::Rect>;  // A match may wrap across lines.
  void Play(std::vector<Target> targets, base::OnceClosure finished = {}, bool landing = false,
            bool visit_last = true);
  void Stop();

 private:
  void OnEvent(ui::Event* event) override;
  void Tick();
  void OnPaint(gfx::Canvas* canvas) override;
  base::RepeatingClosure interrupt_;
  std::vector<Target> targets_;
  base::OnceClosure finished_;
  base::TimeDelta duration_;
  base::RepeatingTimer timer_;
  base::TimeTicks started_;
  bool visit_last_ = true;
  bool reduced_ = false;
};
}  // namespace croffice

#endif  // CROFFICE_WORD_AI_FEEDBACK_H_
