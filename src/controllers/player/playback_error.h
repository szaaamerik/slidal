#pragma once
#include "core/playback_status.h"
#include "core/tidal/client.h"
namespace slidal
{
inline playback::PlaybackFailure playback_failure_kind(const tidal::Error &error)
{
    using playback::PlaybackFailure;
    return error.status == 404 || error.status == 410 ? PlaybackFailure::unavailable
           : error.status == 401                      ? PlaybackFailure::authentication
           : error.status == 408 || error.status / 100 == 5 || (error.status == 0 && error.code.empty())
               ? PlaybackFailure::temporary
               : PlaybackFailure::permanent;
}

}
