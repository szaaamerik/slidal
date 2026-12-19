#include "playback.h"
#include "json.h"
#include "url_policy.h"

#include <mbedtls/base64.h>
#include <psa/crypto.h>
#include <pugixml.hpp>
#include <simdjson.h>
#include <format>

#include <charconv>
#include <cstdlib>
#include <vector>
#include <cstdio>
#include <sstream>

namespace slidal::tidal
{

namespace
{

constexpr std::string_view k_master_key_b64 = "UIlTTEMmmLfGowo/UC60x2H45W6MdGgTRfo/umg4754=";
constexpr std::size_t k_max_dash_segments = 1000;

std::optional<std::vector<unsigned char>> base64_decode(std::string_view text)
{
    std::vector<unsigned char> out(text.size() * 3 / 4 + 4);
    std::size_t written = 0;
    if (mbedtls_base64_decode(out.data(), out.size(), &written,
                              reinterpret_cast<const unsigned char *>(text.data()), text.size()) != 0)
        return std::nullopt;
    out.resize(written);
    return out;
}

std::optional<std::vector<unsigned char>> aes_cbc_decrypt(const std::vector<unsigned char> &payload,
                                                          const std::vector<unsigned char> &key)
{
    static const bool psa_ready = psa_crypto_init() == PSA_SUCCESS;
    if (!psa_ready || payload.size() < 32 || (payload.size() - 16) % 16 != 0 || key.size() != 32)
        return std::nullopt;

    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attributes, PSA_ALG_CBC_NO_PADDING);
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attributes, 256);

    mbedtls_svc_key_id_t key_id = 0;
    if (psa_import_key(&attributes, key.data(), key.size(), &key_id) != PSA_SUCCESS)
        return std::nullopt;

    std::vector<unsigned char> plain(payload.size() - 16);
    std::size_t plain_length = 0;
    const psa_status_t status =
        psa_cipher_decrypt(key_id, PSA_ALG_CBC_NO_PADDING, payload.data(), payload.size(),
                           plain.data(), plain.size(), &plain_length);
    psa_destroy_key(key_id);

    if (status != PSA_SUCCESS || plain_length != payload.size() - 16)
        return std::nullopt;
    return plain;
}

std::string trimmed(std::string_view text)
{
    const std::size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos)
        return {};
    const std::size_t last = text.find_last_not_of(" \t\r\n");
    return std::string{text.substr(first, last - first + 1)};
}

std::string substitute_number(std::string_view template_url, std::uint64_t number)
{
    const std::string token = std::to_string(number);
    std::string result;
    for (std::size_t pos = 0;;) {
        const auto found = template_url.find("$Number$", pos);
        if (found == std::string_view::npos) {
            result.append(template_url.substr(pos));
            break;
        }
        result.append(template_url.substr(pos, found - pos));
        result.append(token);
        pos = found + 8;
    }
    return result;
}

std::vector<std::string> dash_segments(std::string_view mpd,
                                       std::vector<std::uint64_t> *media_starts_ms,
                                       std::uint64_t *duration_ms,
                                       int *bitrate)
{
    pugi::xml_document document;
    if (!document.load_buffer(mpd.data(), mpd.size()))
        return {};

    const pugi::xpath_node base_url = document.select_node("//BaseURL");
    const std::string base = base_url ? trimmed(base_url.node().text().as_string()) : std::string{};

    if (bitrate) {
        if (const auto rep = document.select_node("//Representation[@bandwidth]"))
            *bitrate = rep.node().attribute("bandwidth").as_int(0);
    }

    const pugi::xpath_node segment_template = document.select_node("//*[@media]");
    if (!segment_template)
        return {};

    const pugi::xml_node template_node = segment_template.node();
    const std::string media = template_node.attribute("media").as_string();
    if (media.empty())
        return {};

    const std::string initialization = template_node.attribute("initialization").as_string();
    const std::uint64_t start_number = template_node.attribute("startNumber").as_ullong();
    const std::uint64_t timescale = template_node.attribute("timescale").as_ullong(48000);
    if (timescale == 0)
        return {};

    std::vector<std::string> segments;
    if (!initialization.empty()) {
        auto resolved = resolve_media_url(base, initialization);
        if (!resolved)
            return {};
        segments.push_back(std::move(*resolved));
    }

    std::uint64_t number = start_number;
    std::uint64_t elapsed_ticks = 0;
    for (const pugi::xml_node entry : template_node.child("SegmentTimeline").children("S")) {
        const std::uint64_t segment_ticks = entry.attribute("d").as_ullong();
        const std::uint64_t repeat =
            entry.attribute("r").as_ullong() % (k_max_dash_segments + 1);
        for (std::uint64_t index = 0;
             index <= repeat && segments.size() < k_max_dash_segments; ++index) {
            if (media_starts_ms)
                media_starts_ms->push_back(elapsed_ticks * 1000ULL / timescale);
            auto resolved = resolve_media_url(base, substitute_number(media, number++));
            if (!resolved)
                return {};
            segments.push_back(std::move(*resolved));
            elapsed_ticks += segment_ticks;
        }
    }

    if (duration_ms)
        *duration_ms = elapsed_ticks * 1000ULL / timescale;
    return segments;
}

std::optional<ResolvedTrack> parse_bts(const std::string &manifest)
{
    simdjson::dom::parser parser;
    simdjson::dom::element root;
    if (parser.parse(manifest).get(root) != simdjson::SUCCESS)
        return std::nullopt;

    ResolvedTrack resolved;
    if (const auto urls = json::array(root, "urls")) {
        if (const auto first = json::first(*urls)) {
            std::string_view text;
            if (first->get_string().get(text) == simdjson::SUCCESS) {
                auto validated = resolve_media_url("", text);
                if (!validated)
                    return std::nullopt;
                resolved.url = std::move(*validated);
            }
        }
    }
    if (resolved.url.empty())
        return std::nullopt;

    const std::string key_id = json::str(root, "keyId");
    const auto payload = base64_decode(key_id);
    if (!payload || payload->size() < 40)
        return std::nullopt;

    const auto master_key = base64_decode(k_master_key_b64);
    if (!master_key)
        return std::nullopt;

    const auto decrypted = aes_cbc_decrypt(*payload, *master_key);
    if (!decrypted || decrypted->size() < 24)
        return std::nullopt;

    std::copy_n(decrypted->begin(), 16, resolved.key.begin());
    std::copy_n(decrypted->begin() + 16, 8, resolved.iv.begin());
    resolved.encrypted = true;
    return resolved;
}

} // namespace

std::optional<ResolvedVideoManifest> parse_video_manifest(const std::string &body)
{
    simdjson::dom::parser parser;
    simdjson::dom::element root;
    if (parser.parse(body).get(root) != simdjson::SUCCESS)
        return std::nullopt;

    simdjson::dom::element data;
    if (root["data"].get(data) != simdjson::SUCCESS)
        return std::nullopt;

    ResolvedVideoManifest manifest;
    if (const auto attributes = json::field(data, "attributes")) {
        if (const auto link = json::field(*attributes, "link"))
            manifest.url = json::str(*link, "href");
        if (const auto drm = json::field(*attributes, "drmData"))
            manifest.encrypted = !json::str(*drm, "drmSystem").empty();
    }
    if (manifest.url.empty())
        return std::nullopt;

    auto validated = resolve_media_url("", manifest.url);
    if (!validated)
        return std::nullopt;
    manifest.url = std::move(*validated);
    return manifest;
}

std::optional<std::string> pick_hls_variant(
    const std::string &playlist, std::optional<long> target_bandwidth)
{
    if (playlist.find("#EXT-X-STREAM-INF") == std::string::npos)
        return std::nullopt;

    const auto bandwidth_attribute = [](std::string_view line) -> long {
        constexpr std::string_view name = "BANDWIDTH";
        for (std::size_t pos = line.find(name); pos != std::string_view::npos;
             pos = line.find(name, pos + name.size())) {
            const bool starts_attribute =
                pos == 0 || line[pos - 1] == ':' || line[pos - 1] == ',' || line[pos - 1] == ' ';
            const std::size_t value_pos = pos + name.size();
            if (!starts_attribute || value_pos >= line.size() || line[value_pos] != '=')
                continue;
            long parsed = 0;
            if (std::from_chars(line.data() + value_pos + 1, line.data() + line.size(), parsed).ec == std::errc{})
                return parsed;
        }
        return -1;
    };

    std::vector<std::pair<long, std::string>> variants;
    long pending_bandwidth = -1;
    std::istringstream stream(playlist);
    std::string line;
    while (std::getline(stream, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.empty())
            continue;
        if (line.starts_with("#EXT-X-STREAM-INF")) {
            pending_bandwidth = bandwidth_attribute(line);
            continue;
        }
        if (line.starts_with('#'))
            continue;
        if (pending_bandwidth >= 0)
            variants.emplace_back(pending_bandwidth, line);
        pending_bandwidth = -1;
    }
    if (variants.empty())
        return std::nullopt;

    const auto *best = &variants.front();
    for (const auto &variant : variants) {
        if (target_bandwidth) {
            if (std::labs(variant.first - *target_bandwidth) < std::labs(best->first - *target_bandwidth))
                best = &variant;
        } else if (variant.first > best->first) {
            best = &variant;
        }
    }
    return best->second;
}

std::optional<ResolvedTrack> parse_playback_info(const std::string &body)
{
    simdjson::dom::parser parser;
    simdjson::dom::element root;
    if (parser.parse(body).get(root) != simdjson::SUCCESS)
        return std::nullopt;

    const std::string mime = json::str(root, "manifestMimeType");
    const std::string manifest_b64 = json::str(root, "manifest");
    if (mime.empty() || manifest_b64.empty())
        return std::nullopt;

    const auto manifest_bytes = base64_decode(manifest_b64);
    if (!manifest_bytes)
        return std::nullopt;
    const std::string manifest(reinterpret_cast<const char *>(manifest_bytes->data()),
                               manifest_bytes->size());

    std::optional<ResolvedTrack> resolved;
    if (mime == "application/vnd.tidal.bts")
        resolved = parse_bts(manifest);
    else if (mime == "application/dash+xml") {
        resolved = ResolvedTrack{};
        resolved->dash_segments = dash_segments(manifest, &resolved->dash_segment_starts_ms,
                                                &resolved->dash_duration_ms,
                                                &resolved->bitrate);
        if (resolved->dash_segments.empty())
            resolved.reset();
    }
    if (!resolved)
        return std::nullopt;

    const auto presentation = json::str(root, "assetPresentation");
    if (presentation == "FULL")
        resolved->presentation = AssetPresentation::full;
    else if (presentation == "PREVIEW")
        resolved->presentation = AssetPresentation::preview;

    resolved->bit_depth = static_cast<int>(json::integer(root, "bitDepth"));
    resolved->sample_rate = static_cast<int>(json::integer(root, "sampleRate"));
    if (auto value = json::field(root, "trackReplayGain")) {
        double gain = 0;
        if (value->get_double().get(gain) == simdjson::SUCCESS)
            resolved->track_gain_db = static_cast<float>(gain);
    }
    if (auto value = json::field(root, "albumReplayGain")) {
        double gain = 0;
        if (value->get_double().get(gain) == simdjson::SUCCESS)
            resolved->album_gain_db = static_cast<float>(gain);
    }
    resolved->track_peak = static_cast<float>(json::real(root, "trackPeakAmplitude", 1.0));
    resolved->album_peak = static_cast<float>(json::real(root, "albumPeakAmplitude", 1.0));
    return resolved;
}

std::string_view quality_name(StreamingQuality quality)
{
    switch (quality) {
    case StreamingQuality::low:
        return "LOW";
    case StreamingQuality::high:
        return "HIGH";
    case StreamingQuality::lossless:
        return "LOSSLESS";
    case StreamingQuality::hi_res_lossless:
        return "HI_RES_LOSSLESS";
    }
    return "HI_RES_LOSSLESS";
}

std::optional<StreamingQuality> parse_quality(std::string_view name)
{
    if (name == "LOW")
        return StreamingQuality::low;
    if (name == "HIGH")
        return StreamingQuality::high;
    if (name == "LOSSLESS")
        return StreamingQuality::lossless;
    if (name == "HI_RES_LOSSLESS")
        return StreamingQuality::hi_res_lossless;
    return std::nullopt;
}

std::optional<StreamingQuality> next_quality(StreamingQuality quality)
{
    switch (quality) {
    case StreamingQuality::hi_res_lossless:
        return StreamingQuality::lossless;
    case StreamingQuality::lossless:
        return StreamingQuality::high;
    case StreamingQuality::high:
        return StreamingQuality::low;
    case StreamingQuality::low:
        return std::nullopt;
    }
    return std::nullopt;
}

} // namespace slidal::tidal

namespace slidal::tidal
{

std::string format_quality(int bit_depth, int sample_rate, int bitrate)
{
    if (bit_depth > 0 && sample_rate > 0) {
        if (sample_rate % 1000 == 0)
            return std::format("{}-bit {} kHz", bit_depth, sample_rate / 1000);

        return std::format("{}-bit {:.1f} kHz", bit_depth, sample_rate / 1000.0);
    }

    if (bitrate > 0)
        return std::format("{} kbps", (bitrate + 500) / 1000);

    return {};
}

} // namespace slidal::tidal
