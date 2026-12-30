#pragma once

#include <filesystem>
#include <string>

namespace rh {

// Best-effort metadata collected from documents, images, audio, video and
// fonts. Every field is optional: unsupported formats or malformed files leave
// the corresponding fields empty (or zero) instead of failing the read.
struct MetadataInfo {
  // Common document/image tags.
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

  // Audio tags (MP3 ID3v2, with ID3v1 fallback).
  std::string artist;
  std::string album;
  // Track number as stored in the tag, e.g. "3" or "3/12".
  std::string track;
  // Four-digit year from TYER (ID3v2.3) or TDRC (ID3v2.4).
  std::string year;

  // Video technical tags (MP4/M4V/MOV/M4A and Matroska/WebM).
  // Duration in seconds; 0 when unknown.
  double duration = 0.0;
  // Normalized codec name, e.g. "avc1", "hevc", "av01", "vp09", "mp4v".
  std::string codec;
  // Frames per second; 0 when unknown.
  double frame_rate = 0.0;

  // Internal font names from the TrueType/OpenType 'name' table
  // (TTF/OTF/TTC/OTC).
  std::string font_family;
  std::string font_subfamily;
  std::string font_full_name;

  // EXIF GPS coordinates in decimal degrees (WGS84). `gps` is the formatted
  // "latitude,longitude" pair with six decimals; empty when no GPS is present.
  bool has_gps = false;
  double gps_latitude = 0.0;
  double gps_longitude = 0.0;
  std::string gps;
};

// Reads common document/image/audio/video/font metadata on a best-effort
// basis. Missing handlers or malformed files leave the corresponding fields
// empty instead of failing the whole batch. Returns false only when the source
// does not exist (or an unexpected internal error occurs).
bool ReadMetadata(const std::filesystem::path& source, MetadataInfo& out);

}  // namespace rh
