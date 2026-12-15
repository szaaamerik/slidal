#pragma once

#include <string>

namespace slidal
{

enum class file_pick_status { picked,
                              cancelled,
                              failed };

enum class FilePickError { open, read, local_file_required };

struct FilePickResult {
    file_pick_status status{file_pick_status::cancelled};
    std::string path;
    std::string error;
    FilePickError cause{FilePickError::open};
};

FilePickResult pick_receiver_file(void *owner_window, const char *title);
FilePickResult pick_image_file(void *owner_window);

} // namespace slidal
