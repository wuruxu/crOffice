#ifndef CROFFICE_OFFICE_EDITOR_H_
#define CROFFICE_OFFICE_EDITOR_H_

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "base/unguessable_token.h"
#include "crOffice/word_draft.h"
#include "ui/base/models/image_model.h"
#include "ui/views/view.h"

namespace croffice {

class DocumentReference;
class OfficeEditor;
struct MentionDocument {
  base::UnguessableToken id;
  std::u16string name, directory;
  ui::ImageModel icon;
};
enum class CalculationScope { kSheet, kWorkbook, kFullWorkbook, kRebuildWorkbook };

class EditorHost {
 public:
  virtual std::vector<MentionDocument> MentionDocuments(const OfficeEditor* except) const = 0;
  virtual std::shared_ptr<const DocumentReference> CaptureMention(const OfficeEditor* except,
      const base::UnguessableToken& id) const = 0;
  virtual void RecalculateWorkbooks(CalculationScope scope) = 0;
  virtual void OpenTab(const base::FilePath& path) = 0;
  virtual void OpenDraftTab(WordDraft draft) = 0;
  virtual void EditorChanged(OfficeEditor* editor) = 0;
  virtual void ResumeClose() = 0;
  virtual void CancelClose() = 0;
  virtual bool PathInUse(const OfficeEditor* except, const base::FilePath& path) const = 0;
 protected:
  virtual ~EditorHost() = default;
};

class OfficeEditor : public views::View {
  METADATA_HEADER(OfficeEditor, views::View)
 public:
  virtual std::optional<MentionDocument> MentionInfo() const = 0;
  virtual std::shared_ptr<const DocumentReference> CaptureMention() const = 0;
  virtual void Load(base::FilePath path) = 0;
  virtual void LoadDraft(WordDraft draft) = 0;
  virtual const base::FilePath& path() const = 0;
  virtual const base::FilePath& save_destination() const = 0;
  virtual bool IsWordDocument() const = 0;
  virtual bool IsSlideDocument() const = 0;
  virtual bool IsStartPage() const = 0;
  virtual std::u16string TabTitle() const = 0;
  virtual const ui::ImageModel& icon() const = 0;
  virtual bool IsCommandIdEnabled(int id) const = 0;
  virtual bool IsViewCommandChecked(int id) const = 0;
  virtual bool RecalculateSpreadsheet(CalculationScope scope) = 0;
  virtual void ExecuteCommand(int id) = 0;
  virtual void SetToolsVisible(bool visible) = 0;
  virtual bool ScrollWorksheet(const ui::ScrollEvent& event) = 0;
  virtual void LeaveTab() = 0;
  virtual void EnterTab() = 0;
  virtual bool CanClose() = 0;
  virtual void ResetClose() = 0;
};

std::unique_ptr<OfficeEditor> CreateOfficeEditor(EditorHost& host);

}  // namespace croffice

#endif
