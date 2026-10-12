// Web Studio files (web/studio) embedded in fe_service at build time
// (cmake/EmbedStudio.cmake). The service answers GET / and GET /<name> from this table only:
// a request path is looked up, never joined to a file system path.
#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

namespace fe::service::detail {

struct StudioAsset {
  // File name in web/studio ("index.html", "studio.js").
  std::string_view name;
  const unsigned char* data = nullptr;
  std::size_t size = 0;
};

const std::vector<StudioAsset>& studio_assets();

}  // namespace fe::service::detail
