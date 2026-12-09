#pragma once

#include "core/tidal/models.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace slidal
{

// A recent search is either a bare search term (query set, id empty) or a
// media item the user opened from search (id set). key is unique per entry.
struct RecentSearch {
    std::string key;
    std::string query;
    std::string id;
    std::string title;
    std::string subtitle;
    std::string cover_url;
    tidal::MediaCardKind kind{tidal::MediaCardKind::track};
    bool is_explicit{false};
};

class RecentSearchStore
{
  public:
    RecentSearchStore();

    [[nodiscard]] const std::vector<RecentSearch> &all() const { return recents_; }

    void record_term(std::string_view query);
    void record_item(const tidal::MediaCard &card);
    void remove(std::string_view key);
    void clear();

  private:
    void load();
    void save() const;

    std::vector<RecentSearch> recents_;
    std::filesystem::path path_;
};

} // namespace slidal
