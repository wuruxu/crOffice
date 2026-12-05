#include "crOffice/slide_notes_print.h"

#include <cairo-pdf.h>

#include "base/files/file.h"
#include "base/files/scoped_temp_dir.h"
#include "base/functional/bind.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/thread_pool.h"
#include "components/dbus/thread_linux/dbus_thread_linux.h"
#include "components/dbus/xdg/portal.h"
#include "components/dbus/xdg/request.h"
#include "dbus/bus.h"
#include "third_party/skia/include/core/SkBitmap.h"
#include "ui/gfx/image/image.h"
#include "ui/linux/linux_ui_delegate.h"

namespace croffice {
// Each bitmap is released after its page is written on the PDF sequence.
class OfficePdfJob {
 public:
  explicit OfficePdfJob(gfx::Size paper) : paper_(paper) {}
  ~OfficePdfJob() { if (pdf_) cairo_surface_destroy(pdf_); }
  bool Append(SkBitmap image) {
    if (image.colorType() != kN32_SkColorType || !image.getPixels()) return false;
    const double width = paper_.width() * .75, height = paper_.height() * .75;
    if (!pdf_) {
      if (!temp_.CreateUniqueTempDir()) return false;
      pdf_ = cairo_pdf_surface_create(temp_.GetPath().AppendASCII("print.pdf").value().c_str(), width, height);
    }
    auto* raster = cairo_image_surface_create_for_data(static_cast<unsigned char*>(image.getPixels()),
        CAIRO_FORMAT_ARGB32, image.width(), image.height(), image.rowBytes());
    static cairo_user_data_key_t pixels_key;
    auto pixels = std::make_unique<SkBitmap>(image);
    if (cairo_surface_set_user_data(raster, &pixels_key, pixels.get(),
        [](void* owner) { delete static_cast<SkBitmap*>(owner); }) != CAIRO_STATUS_SUCCESS) {
      cairo_surface_destroy(raster);
      return false;
    }
    pixels.release();
    auto* canvas = cairo_create(pdf_);
    cairo_scale(canvas, width / image.width(), height / image.height());
    cairo_set_source_surface(canvas, raster, 0, 0);
    cairo_paint(canvas);
    cairo_show_page(canvas);
    const bool ok = cairo_status(canvas) == CAIRO_STATUS_SUCCESS && cairo_surface_status(pdf_) == CAIRO_STATUS_SUCCESS;
    cairo_destroy(canvas);
    cairo_surface_destroy(raster);
    return ok;
  }
  base::ScopedFD Finish() {
    cairo_surface_finish(pdf_);
    if (cairo_surface_status(pdf_) != CAIRO_STATUS_SUCCESS) return {};
    base::File file(temp_.GetPath().AppendASCII("print.pdf"), base::File::FLAG_OPEN | base::File::FLAG_READ);
    return base::ScopedFD(file.TakePlatformFile());
  }
 private:
  gfx::Size paper_;
  base::ScopedTempDir temp_;
  cairo_surface_t* pdf_ = nullptr;
};

SlideNotesPrinter::SlideNotesPrinter() = default;
SlideNotesPrinter::~SlideNotesPrinter() = default;

void SlideNotesPrinter::Print(const gfx::Image& page, gfx::Size paper, std::u16string title,
                             gfx::AcceleratedWidget parent, base::OnceCallback<void(bool)> callback) {
  PrintPages(1, paper, std::move(title), parent,
      base::BindRepeating([](gfx::Image image, int64_t, PageReply reply) { std::move(reply).Run(std::move(image)); }, page),
      std::move(callback));
}

void SlideNotesPrinter::PrintPages(int64_t count, gfx::Size paper, std::u16string title, gfx::AcceleratedWidget parent,
                                  RenderPage render, base::OnceCallback<void(bool)> callback) {
  if (count <= 0 || paper.IsEmpty() || finished_) { std::move(callback).Run(false); return; }
  title_ = base::UTF16ToUTF8(title);
  parent_ = parent;
  finished_ = std::move(callback);
  page_ = 0;
  count_ = count;
  render_ = std::move(render);
  job_ = base::SequenceBound<OfficePdfJob>(base::ThreadPool::CreateSequencedTaskRunner(
      {base::MayBlock(), base::TaskPriority::USER_VISIBLE}), paper);
  NextPage(true);
}

void SlideNotesPrinter::NextPage(bool ok) {
  if (!ok) { Prepared({}); return; }
  if (page_ < count_) {
    render_.Run(page_++, base::BindOnce(&SlideNotesPrinter::ReceivedPage, weak_.GetWeakPtr()));
  } else {
    job_.AsyncCall(&OfficePdfJob::Finish).Then(base::BindOnce(&SlideNotesPrinter::Prepared, weak_.GetWeakPtr()));
  }
}

void SlideNotesPrinter::ReceivedPage(gfx::Image image) {
  if (image.IsEmpty()) { Prepared({}); return; }
  job_.AsyncCall(&OfficePdfJob::Append).WithArgs(image.AsBitmap()).Then(
      base::BindOnce(&SlideNotesPrinter::NextPage, weak_.GetWeakPtr()));
}

void SlideNotesPrinter::Prepared(base::ScopedFD file) {
  job_.Reset();
  render_.Reset();
  if (!file.is_valid()) { std::move(finished_).Run(false); return; }
  dbus_xdg::RequestXdgDesktopPortal(dbus_thread_linux::GetSharedSessionBus().get(),
      base::BindOnce(&SlideNotesPrinter::ShowDialog, weak_.GetWeakPtr(), std::move(file)));
}

void SlideNotesPrinter::ShowDialog(base::ScopedFD file, uint32_t version) {
  if (!version) { std::move(finished_).Run(false); return; }
  if (auto* delegate = ui::LinuxUiDelegate::GetInstance()) {
    delegate->ExportWindowHandle(parent_, base::BindOnce(&SlideNotesPrinter::Submit, weak_.GetWeakPtr(), std::move(file)));
  } else Submit(std::move(file), {});
}

void SlideNotesPrinter::Submit(base::ScopedFD file, std::string handle) {
  auto bus = dbus_thread_linux::GetSharedSessionBus();
  auto* proxy = bus->GetObjectProxy("org.freedesktop.portal.Desktop", dbus::ObjectPath("/org/freedesktop/portal/desktop"));
  request_ = std::make_unique<dbus_xdg::Request>(bus, proxy, "org.freedesktop.portal.Print", "Print", dbus_xdg::Dictionary{},
      base::BindOnce([](base::WeakPtr<SlideNotesPrinter> self, dbus_xdg::Results result) {
        if (!self) return;
        self->request_.reset();
        std::move(self->finished_).Run(result.has_value() || result.error() == dbus_xdg::ResponseError::kRequestCancelledByUser);
      }, weak_.GetWeakPtr()), handle, title_, file);
}

}  // namespace croffice
