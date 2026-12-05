#ifndef CROFFICE_SLIDE_VIDEO_H_
#define CROFFICE_SLIDE_VIDEO_H_

#include <memory>
#include <optional>
#include <string>

#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/timer/timer.h"
#include "crPlayer/media/cr_media_player.h"
#include "media/gfx/paint_canvas_video_renderer.h"

namespace gfx { class Canvas; }
namespace croffice {
struct PackageData;
struct SlideVideoClip;

class SlideVideo : public crplayer::CrMediaPlayerObserver, public crplayer::CrMediaPlayer::VideoSink {
 public:
  explicit SlideVideo(base::RepeatingClosure repaint);
  ~SlideVideo() override;
  void Open(std::shared_ptr<const PackageData> source, const SlideVideoClip& clip);
  void SetPaused(bool paused);
  std::optional<double> Progress() const;
  void SeekFraction(double fraction);
  bool paused() const { return paused_; }
  bool active() const { return !finished_; }
  bool Paint(gfx::Canvas& canvas, gfx::Size size, bool fit = false);

 private:
  void Start(std::string bytes);
  void OnStateChanged(crplayer::PlayerState state) override;
  void OnMetadata(const crplayer::MediaMetadata& metadata) override;
  void OnBufferingChanged(bool buffering) override;
  void OnTimeChanged(base::TimeDelta position) override;
  void FinishClip();
  void OnPlaybackEnded() override;
  void OnPlaybackError(const crplayer::PlayerError&) override;
  void SubmitFrame(scoped_refptr<media::VideoFrame> frame) override;
  void ClearFrame() override;

  base::RepeatingClosure repaint_;
  float volume_ = 1.f;
  bool paused_ = false;
  bool starting_ = true, seeking_start_ = false, playing_ = false, buffering_ = false, finished_ = false;
  base::TimeDelta start_, trim_end_, position_;
  std::optional<base::TimeDelta> end_, duration_;
  base::OneShotTimer end_timer_;
  media::PaintCanvasVideoRenderer::PaintParams params_;
  media::PaintCanvasVideoRenderer renderer_;
  scoped_refptr<media::VideoFrame> frame_;
  std::unique_ptr<crplayer::CrMediaPlayer> player_;
  base::WeakPtrFactory<SlideVideo> weak_{this};
};
}  // namespace croffice
#endif
