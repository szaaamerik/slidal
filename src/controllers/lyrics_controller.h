#pragma once

#include "app-window.h"

#include "core/tidal/client.h"
#include "core/tidal/lyrics.h"
#include "core/tidal/models.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace slidal
{

class LyricsController
{
  public:
    LyricsController(tidal::TidalClient &client, slint::ComponentHandle<AppWindow> window);

    void on_track_changed(const Track &track);
    void set_position(std::int64_t position_ms);
    void reset();

  private:
    struct StereoSearch {
        tidal::Track source;
        std::string search_id;
        std::string isrc;
        std::vector<int> candidates;

        bool add_matches(const std::vector<tidal::Track> &tracks);
    };

    void fetch(const Track &track);
    void find_stereo_track(int track_id, std::uint64_t generation);
    void search_stereo_page(std::shared_ptr<StereoSearch> search, std::uint64_t generation,
                            std::string cursor = {});
    void fetch_stereo_lyrics(std::shared_ptr<StereoSearch> search, std::uint64_t generation,
                             std::size_t index = 0);
    void finish(int track_id, tidal::Lyrics lyrics);
    void fail();
    void apply(tidal::Lyrics lyrics);

    tidal::TidalClient &client_;
    slint::ComponentHandle<AppWindow> window_;
    std::shared_ptr<slint::VectorModel<LyricRow>> model_ =
        std::make_shared<slint::VectorModel<LyricRow>>();
    std::unordered_map<int, tidal::Lyrics> cache_;
    std::vector<tidal::LyricLine> lines_;
    std::int64_t active_{-1};
    std::optional<std::int64_t> last_position_;
    std::uint64_t generation_{0};
    int applied_id_{0};
};

} // namespace slidal
