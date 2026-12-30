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
  // Descriptive tags shared by images (XMP/IPTC/PNG/WebP), audio (Vorbis
  // comments) and video (iTunes/Matroska tags). For images, when no explicit
  // subject is available, `subject` mirrors `description` (and vice versa).
  // Multiple creators/authors are joined with "/".
  std::string description;
  // Multi-value tags (XMP dc:subject, IPTC keywords, PNG Keywords) are joined
  // with "; ". Empty when not present.
  std::string keywords;
  std::string copyright;
  // Date fields are stored as compact "yyyyMMddHHmmss" local time.
  // MP4/MOV and Matroska container dates are converted from UTC and therefore
  // hold UTC digits; XMP/IPTC dates keep the digits from the source without
  // timezone conversion.
  std::string created;
  std::string modified;
  std::string taken;
  std::string make;
  std::string model;
  int width = 0;
  int height = 0;

  // Audio tags (MP3 ID3v2 with ID3v1 fallback, FLAC Vorbis comments and OGG
  // Vorbis/Opus comment headers). Multiple artists are joined with "/".
  std::string artist;
  std::string album;
  // Track number as stored in the tag, e.g. "3" or "3/12".
  std::string track;
  // Four-digit year from TYER/TDRC (ID3), DATE/YEAR (Vorbis), ©day (MP4) or
  // DATE/DATE_RELEASED (Matroska).
  std::string year;

  // Audio/video technical tags (MP4/M4V/MOV/M4A, Matroska/WebM, MP3, FLAC and
  // OGG).
  // Duration in seconds; 0 when unknown.
  double duration = 0.0;
  // Normalized codec name, e.g. "avc1", "hevc", "av01", "vp09", "mp4v" for
  // video and "mp3", "aac", "flac", "vorbis", "opus" for audio.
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

  // Offline GPS reverse lookup (META-006, optional). Populated only when a
  // valid GPS coordinate is present and lies within 250 km of one of the
  // built-in major cities. Names are English; `gps_region` is a province,
  // state or equivalent. No online service is used and the table is a small
  // curated subset, so remote locations or small towns legitimately leave
  // these fields empty.
  std::string gps_city;
  std::string gps_region;
  std::string gps_country;
};

// Reads common document/image/audio/video/font metadata on a best-effort
// basis. Missing handlers or malformed files leave the corresponding fields
// empty instead of failing the whole batch. Returns false only when the source
// does not exist (or an unexpected internal error occurs).
bool ReadMetadata(const std::filesystem::path& source, MetadataInfo& out);

}  // namespace rh
