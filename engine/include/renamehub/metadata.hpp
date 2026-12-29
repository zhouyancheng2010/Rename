#pragma once

#include <filesystem>
#include <string>

namespace rh {

struct MetadataInfo {
  std::string title;
  std::string author;
  std::string subject;
  // Date fields are stored as compact "yyyyMMddHHmmss" local time.
  std::string created;
  std::string modified;
  std::string taken;
  std::string make;
  std::string model;
  int width = 0;
  int height = 0;
};

// Reads common document/image metadata on a best-effort basis. Missing
// handlers or malformed files leave the corresponding fields empty instead of
// failing the whole batch.
bool ReadMetadata(const std::filesystem::path& source, MetadataInfo& out);

}  // namespace rh
