#pragma once
#include "core/tidal/client.h"
#include "core/tidal/models.h"
#include <memory>

namespace slidal
{
class QueueMetadataLoader
{
  public:
    using Deliver = std::function<void(std::size_t, const std::vector<tidal::Track> &)>;
    QueueMetadataLoader(tidal::TidalClient &client, Deliver deliver);
    void reset();
    void enqueue(std::size_t first, std::vector<tidal::Track> tracks);
    static tidal::Track merge_track(tidal::Track catalog, const tidal::Track &phone);
    static constexpr std::string_view k_track_includes = "albums,albums.coverArt,artists";

  private:
    struct State;
    std::shared_ptr<State> state_;
};
}
