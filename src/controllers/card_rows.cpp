#include "card_rows.h"

#include "controllers/cover_loader.h"
#include "core/tidal/client.h"
#include "core/tidal/routes.h"

#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace slidal
{

namespace
{

void load_playlist_duration_page(tidal::TidalClient &client, std::string id, std::string cursor,
                                 int seconds, std::function<bool()> is_current,
                                 std::function<void(int)> completed)
{
    tidal::Params params{{"include", "items"}};
    if (!cursor.empty())
        params.emplace_back("page[cursor]", std::move(cursor));
    const auto route = tidal::routes::playlist_items(id);
    client.get_json<tidal::PlaylistItemsPage>(
        route, std::move(params), tidal::parse_playlist_items,
        [&client, id = std::move(id), seconds, is_current = std::move(is_current),
         completed = std::move(completed)](tidal::PlaylistItemsPage page) mutable {
            if (!is_current())
                return;
            for (const auto &track : page.tracks) {
                if (track.duration <= 0 || track.duration > std::numeric_limits<int>::max() - seconds)
                    return;
                seconds += track.duration;
            }
            if (page.next_cursor.empty())
                completed(seconds);
            else
                load_playlist_duration_page(client, std::move(id), std::move(page.next_cursor),
                                            seconds, std::move(is_current), std::move(completed));
        },
        [](const tidal::Error &) {});
}

}

void load_row_playlist_duration(tidal::TidalClient &client,
                                const std::shared_ptr<slint::VectorModel<HomeRowRef>> &rows,
                                std::size_t index, std::function<bool()> is_current)
{
    const auto row = rows->row_data(index).value();
    if (row.duration > 0 || row.id.empty() ||
        (row.kind != MediaKind::Playlist && row.kind != MediaKind::Mix))
        return;

    load_playlist_duration_page(client, std::string{std::string_view(row.id)}, {}, 0, std::move(is_current),
        [rows, index](int seconds) {
            auto entry = rows->row_data(index).value();
            entry.duration = seconds;
            rows->set_row_data(index, entry);
        });
}

MediaKind to_media_kind(tidal::MediaCardKind kind)
{
    switch (kind) {
    case tidal::MediaCardKind::album:
        return MediaKind::Album;
    case tidal::MediaCardKind::artist:
        return MediaKind::Artist;
    case tidal::MediaCardKind::playlist:
        return MediaKind::Playlist;
    case tidal::MediaCardKind::mix:
        return MediaKind::Mix;
    case tidal::MediaCardKind::track:
        return MediaKind::Track;
    case tidal::MediaCardKind::folder:
        return MediaKind::Folder;
    case tidal::MediaCardKind::video:
        return MediaKind::Video;
    }
    return MediaKind::None;
}

MediaCardRef to_card_ref(const tidal::MediaCard &card, slint::Image cover)
{
    return {
        slint::SharedString{card.id},
        slint::SharedString{card.title},
        slint::SharedString{card.subtitle},
        std::move(cover),
        to_media_kind(card.kind),
        slint::SharedString{card.owner_id},
        card.is_explicit,
        card.artist_id > 0 ? slint::SharedString{std::to_string(card.artist_id)} : slint::SharedString{},
    };
}

void append_card_rows(CoverLoader &covers,
                      const std::shared_ptr<slint::VectorModel<MediaCardRef>> &model,
                      std::span<const tidal::MediaCard> cards, std::function<bool()> is_current)
{
    for (const auto &card : cards) {
        const auto index = model->row_count();
        model->push_back(to_card_ref(card));
        const std::string url = tidal::cover_url(card.cover, k_card_cover_size);
        if (url.empty())
            continue;

        if (auto cached = covers.get(url); cached.size().width > 0) {
            auto row = model->row_data(index).value();
            row.cover = std::move(cached);
            model->set_row_data(index, row);
            continue;
        }

        covers.when_ready(url, [model, index, is_current](slint::Image image) {
            if (is_current && !is_current())
                return;
            auto row = model->row_data(index).value();
            row.cover = std::move(image);
            model->set_row_data(index, row);
        });
    }
}

std::shared_ptr<slint::VectorModel<MediaCardRef>>
build_card_model(CoverLoader &covers, std::span<const tidal::MediaCard> cards,
                 std::function<bool()> is_current)
{
    auto model = std::make_shared<slint::VectorModel<MediaCardRef>>();
    append_card_rows(covers, model, cards, std::move(is_current));
    return model;
}

}
