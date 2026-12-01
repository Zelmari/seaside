#ifndef SEASIDE_MEDIA_PLAYBACK_HPP
#define SEASIDE_MEDIA_PLAYBACK_HPP

#include <memory>

namespace seaside {

class SessionBus;

enum class PlaybackAction { play_pause, previous, next };

// Uses the compositor's async login bus. Destroy before replacing the bus.
class MediaPlayback final {
  public:
    static std::unique_ptr<MediaPlayback> start(SessionBus &bus) noexcept;
    void invoke(PlaybackAction action) noexcept;

  private:
    struct Impl;
    explicit MediaPlayback(std::shared_ptr<Impl> impl) noexcept;
    std::shared_ptr<Impl> impl_;
};

} // namespace seaside
#endif
