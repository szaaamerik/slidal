#pragma once

#include "models.h"

#include <simdjson.h>

#include <optional>
#include <string>
#include <vector>

namespace slidal::tidal
{

struct Credit {
    std::string name;
    std::string role;
    std::string artist_id;
};

struct TrackCredits {
    std::string id;
    std::string title;
    int disc{0};
    int number{0};
    std::vector<Credit> credits;
    std::string next_cursor;
};

struct CreditsPage {
    std::vector<TrackCredits> tracks;
    std::string next_cursor;
};

struct ContributionTrack {
    Track track;
    std::string roles;
    std::vector<int> categories;
};

struct ContributionPage {
    std::vector<ContributionTrack> tracks;
    int offset{0};
    int received{0};
    int total{0};
};

struct RoleCategory {
    int id{0};
    std::string name;
};

struct ContributorPage {
    std::string artist_name;
    std::string data_path;
    std::vector<RoleCategory> categories;
    ContributionPage first;
};

[[nodiscard]] std::optional<ContributorPage> parse_contributor_page(simdjson::dom::element root);
[[nodiscard]] std::optional<ContributionPage> parse_contribution_page(simdjson::dom::element root);

[[nodiscard]] std::optional<TrackCredits> parse_track_credits(simdjson::dom::element root);
[[nodiscard]] std::optional<CreditsPage> parse_album_credits(simdjson::dom::element root);

}
