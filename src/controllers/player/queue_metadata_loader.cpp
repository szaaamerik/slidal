#include "queue_metadata_loader.h"
#include <algorithm>
#include <deque>
#include <iterator>

namespace slidal
{
namespace
{
constexpr std::size_t k_catalog_track_limit = 20;
}

tidal::Track QueueMetadataLoader::merge_track(tidal::Track catalog, const tidal::Track &phone)
{
    catalog.is_uploaded = catalog.is_uploaded || phone.is_uploaded;
    const bool use_upload_title = catalog.is_uploaded && !phone.title.empty() && phone.title != "Unknown";
    if (catalog.title.empty() || use_upload_title)
        catalog.title = phone.title;
    if (catalog.artists.empty() || (catalog.is_uploaded && !phone.artists.empty()))
        catalog.artists = phone.artists;
    if (catalog.album.empty())
        catalog.album = phone.album;
    if (catalog.duration <= 0)
        catalog.duration = phone.duration;
    if (catalog.cover.empty())
        catalog.cover = phone.cover;
    catalog.item_id = phone.item_id;
    catalog.is_video = phone.is_video;
    return catalog;
}

struct QueueMetadataLoader::State : std::enable_shared_from_this<State> {
    State(tidal::TidalClient &client, Deliver deliver) : client(client), deliver(std::move(deliver)) {}
    tidal::TidalClient &client;
    Deliver deliver;
    std::uint64_t generation{};
    struct CatalogBatch {
        std::size_t first;
        std::vector<tidal::Track> rows;
    };
    std::deque<CatalogBatch> waiting;
    std::size_t in_flight{};
    void reset()
    {
        ++generation;
        waiting.clear();
    }

    void pump_catalog()
    {
        constexpr std::size_t max_concurrent_requests = 4;
        while (in_flight < max_concurrent_requests && !waiting.empty()) {
            auto batch = std::move(waiting.front());
            waiting.pop_front();
            tidal::Params params{{"include", std::string{k_track_includes}}};
            for (const auto &row : batch.rows)
                if (!row.is_video)
                    params.emplace_back("filter[id]", std::to_string(row.id));
            if (params.size() == 1)
                continue;
            ++in_flight;
            hydrate_queue_page(batch.first, std::move(params), std::move(batch.rows));
        }
    }

    void batch_finished()
    {
        --in_flight;
        pump_catalog();
    }

    void hydrate_queue_page(std::size_t first, tidal::Params params, std::vector<tidal::Track> rows,
                            std::string cursor = {})
    {
        auto query = params;
        if (!cursor.empty())
            query.emplace_back("page[cursor]", cursor);
        client.get_json<tidal::PlaylistItemsPage>(
            tidal::routes::tracks(), std::move(query), tidal::parse_playlist_items,
            [weak = weak_from_this(), generation = generation, first, params = std::move(params),
             rows = std::move(rows), cursor = std::move(cursor)](tidal::PlaylistItemsPage page) mutable {
                const auto state = weak.lock();
                if (!state)
                    return;
                if (state->generation != generation) {
                    state->batch_finished();
                    return;
                }
                for (auto &row : rows) {
                    if (row.is_video)
                        continue;
                    if (const auto match = std::ranges::find(page.tracks, row.id, &tidal::Track::id);
                        match != page.tracks.end())
                        row = merge_track(*match, row);
                }
                state->deliver(first, rows);
                if (!page.next_cursor.empty() && page.next_cursor != cursor)
                    state->hydrate_queue_page(first, std::move(params), std::move(rows), std::move(page.next_cursor));
                else
                    state->batch_finished();
            },
            [weak = weak_from_this()](tidal::Error) {
                if (auto state = weak.lock())
                    state->batch_finished();
            });
    }

    void enqueue(std::size_t first, std::vector<tidal::Track> rows)
    {
        for (std::size_t start = 0; start < rows.size(); start += k_catalog_track_limit) {
            auto count = std::min(k_catalog_track_limit, rows.size() - start);
            auto begin = std::make_move_iterator(rows.begin() + start);
            waiting.push_back({first + start, std::vector<tidal::Track>(begin, begin + count)});
        }
        pump_catalog();
    }
};
QueueMetadataLoader::QueueMetadataLoader(tidal::TidalClient &client, Deliver deliver)
    : state_(std::make_shared<State>(client, std::move(deliver)))
{
}

void QueueMetadataLoader::reset()
{
    state_->reset();
}

void QueueMetadataLoader::enqueue(std::size_t first, std::vector<tidal::Track> tracks)
{
    state_->enqueue(first, std::move(tracks));
}
}
