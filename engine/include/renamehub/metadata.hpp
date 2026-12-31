#pragma once

#include <filesystem>
#include <string>

namespace rh {

// Best-effort metadata collected from documents, images, audio, video and
// fonts. Every field is optional: unsupported formats or malformed files leave
// the corresponding fields empty (or zero) instead of failing the read.
//
// Supported container families (see engine/src/metadata.cpp for the exact
// limits and unsupported features):
//   * PDF: Info dictionary (/Title, /Author, /Subject, /Keywords,
//     /CreationDate, /ModDate, /Creator, /Producer) read from the trailer
//     /Info reference or, when no trailer is present, from an unambiguous
//     object dictionary. Encrypted PDFs (/Encrypt) are never decrypted and are
//     reported through `encrypted`.
//   * OOXML (docx/xlsx/pptx/docm/xlsm/pptm): docProps/core.xml and
//     docProps/app.xml read in-process from the ZIP package (stored and
//     deflated entries, bounded size).
//   * Images: JPEG/PNG/TIFF/WebP EXIF + XMP + IPTC (JPEG APP1/APP13, PNG
//     eXIf/iTXt/tEXt/zTXt, TIFF IFD, WebP EXIF/XMP chunks); HEIC/HEIF/AVIF
//     still images via ISOBMFF (ftyp brand, meta/iinf/iloc/iref/iprp/ispe,
//     Exif item, XMP uuid box or mime item). HEIF/AVIF thumbnails, grids,
//     image sequences and multi-frame animations are not decoded; only the
//     primary item's metadata is read.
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

  // Document properties (META-002/META-003). `category` comes from
  // docProps/core.xml (cp:category) and `last_modified_by` from
  // cp:lastModifiedBy. `application`, `app_version`, `company` and `manager`
  // come from docProps/app.xml (Application/AppVersion/Company/Manager); for
  // PDFs `application` is the /Creator entry with /Producer as fallback.
  // Empty when not present. Note: the rules engine mapping for these fields is
  // intentionally left to a follow-up change so this header change stays
  // additive.
  std::string category;
  std::string application;
  std::string app_version;
  std::string company;
  std::string manager;
  std::string last_modified_by;

  // True when the source is encrypted or password-protected and was therefore
  // not read: PDFs with an /Encrypt dictionary (user or owner password), OOXML
  // files whose bytes are an OLE/CFB compound container (normally a
  // password-protected package, or a legacy binary file using an OOXML
  // extension), and ZIP entries with the encryption flag. All other metadata
  // fields are left empty in that case; the read itself still succeeds
  // (ReadMetadata returns true unless the file cannot be opened).
  bool encrypted = false;
};

// Reads common document/image/audio/video/font metadata on a best-effort
// basis. Missing handlers or malformed files leave the corresponding fields
// empty instead of failing the whole batch. Returns false only when the source
// does not exist (or an unexpected internal error occurs).
//
// Safety limits: individual text fields are clamped to 64 KiB of UTF-8; PDF
// files larger than 32 MiB are skipped; OOXML core.xml/app.xml entries are
// rejected above 1 MiB uncompressed; HEIF/AVIF meta boxes are capped at
// 16 MiB. Parsers never follow external references, never execute code and
// never write to disk.
bool ReadMetadata(const std::filesystem::path& source, MetadataInfo& out);

}  // namespace rh
