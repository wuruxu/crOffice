#ifndef CROFFICE_SLIDE_NOTES_PRINT_H_
#define CROFFICE_SLIDE_NOTES_PRINT_H_

#include <memory>
#include <string>

#include "base/files/scoped_file.h"
#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/threading/sequence_bound.h"
#include "ui/gfx/image/image.h"
#include "ui/gfx/geometry/size.h"
#include "ui/gfx/native_ui_types.h"

namespace dbus_xdg { class Request; }


namespace croffice {

class OfficePdfJob;

class SlideNotesPrinter {
 public:
  SlideNotesPrinter();
  ~SlideNotesPrinter();
  void Print(const gfx::Image& page, gfx::Size paper, std::u16string title,
             gfx::AcceleratedWidget parent, base::OnceCallback<void(bool)> callback);

  using PageReply = base::OnceCallback<void(gfx::Image)>;
  using RenderPage = base::RepeatingCallback<void(int64_t, PageReply)>;
  void PrintPages(int64_t count, gfx::Size paper, std::u16string title, gfx::AcceleratedWidget parent,
                  RenderPage render, base::OnceCallback<void(bool)> callback);

 private:
  void NextPage(bool ok);
  void ReceivedPage(gfx::Image image);
  base::SequenceBound<OfficePdfJob> job_;
  RenderPage render_;
  int64_t page_ = 0, count_ = 0;
  void Prepared(base::ScopedFD file);
  void ShowDialog(base::ScopedFD file, uint32_t version);
  void Submit(base::ScopedFD file, std::string handle);

  std::string title_;
  gfx::AcceleratedWidget parent_;
  base::OnceCallback<void(bool)> finished_;
  std::unique_ptr<dbus_xdg::Request> request_;
  base::WeakPtrFactory<SlideNotesPrinter> weak_{this};
};

}  // namespace croffice
#endif
