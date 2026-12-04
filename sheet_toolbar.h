#ifndef CROFFICE_SHEET_TOOLBAR_H_
#define CROFFICE_SHEET_TOOLBAR_H_

#include "base/functional/callback.h"
#include "crOffice/office_document.h"
#include "ui/menus/simple_menu_model.h"
#include "ui/views/controls/textfield/textfield_controller.h"
#include "ui/views/view.h"

namespace views {
class ImageButton;
class MenuButton;
class MenuRunner;
class Label;
}

namespace libcr { class ColorPaletteButton; }

namespace croffice {

class ToolbarFonts;

class SheetToolbar : public views::View, public views::TextfieldController,
                    public ui::SimpleMenuModel::Delegate {
  METADATA_HEADER(SheetToolbar, views::View)
 public:
  SheetToolbar(base::RepeatingCallback<void(std::u16string_view)> edit,
               base::RepeatingCallback<void(bool)> finish, base::RepeatingClosure recalculate,
               base::RepeatingCallback<void(std::string_view)> aggregate,
               base::RepeatingCallback<void(SheetTrack, double)> resize, base::RepeatingCallback<void(CellFormatCommand, const CharacterFormat&)> format);
  ~SheetToolbar() override;
  void Update(size_t sheet, std::optional<CellAddress> address, std::u16string_view input, bool editable,
              bool recalculate, std::optional<SheetTrack> row, std::optional<SheetTrack> column,
              const CellStyle* style, std::string_view decimal_format, bool editing, std::string_view normal_font, double normal_points, const SheetThemePalette& palette);
  views::Textfield* input() const { return input_; }
  bool IsFormulaAction(const views::View* view) const;

 private:
  void OnAfterUserAction(views::Textfield* sender) override;
  bool HandleKeyEvent(views::Textfield* sender, const ui::KeyEvent& key) override;
  void OpenAggregates(const ui::Event& event);
  void OpenFormats(const ui::Event& event);
  bool IsCommandIdChecked(int id) const override;
  void OpenSizes(bool rows, const ui::Event& event);
  void ExecuteCommand(int id, int flags) override;

  base::RepeatingCallback<void(std::u16string_view)> edit_;
  base::RepeatingCallback<void(bool)> finish_;
  base::RepeatingCallback<void(SheetTrack, double)> resize_;
  base::RepeatingCallback<void(CellFormatCommand, const CharacterFormat&)> format_;
  base::RepeatingCallback<void(std::string_view)> aggregate_;
  raw_ptr<views::ImageButton> sum_;
  raw_ptr<views::ImageButton> currency_, increase_decimals_, decrease_decimals_;
  raw_ptr<views::MenuButton> aggregates_;
  raw_ptr<ToolbarFonts> fonts_;
  raw_ptr<views::MenuButton> format_button_;
  raw_ptr<libcr::ColorPaletteButton> font_color_, fill_color_;
  std::optional<SheetThemePalette> palette_;
  std::optional<int> number_format_;
  std::optional<std::pair<size_t, CellAddress>> location_;
  raw_ptr<views::Label> address_;
  raw_ptr<views::Textfield> input_;
  raw_ptr<views::ImageButton> recalculate_, accept_, cancel_;
  std::map<CellFormatCommand, std::pair<int, raw_ptr<views::ImageButton>>> formats_;
  raw_ptr<views::MenuButton> row_button_, column_button_;
  std::optional<SheetTrack> row_, column_, menu_track_;
  ui::SimpleMenuModel sizes_{this};
  std::unique_ptr<views::MenuRunner> runner_;
};

}  // namespace croffice
#endif  // CROFFICE_SHEET_TOOLBAR_H_
