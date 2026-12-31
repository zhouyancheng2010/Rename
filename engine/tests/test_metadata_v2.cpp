#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "renamehub/filesystem.hpp"
#include "renamehub/metadata.hpp"

namespace {

using namespace rh;

struct TempDirectory {
  std::filesystem::path path;

  TempDirectory() {
    path = std::filesystem::temp_directory_path() /
           ("renamehub-meta-v2-tests-" + GenerateRandomHex(8));
    std::filesystem::create_directories(path);
  }

  ~TempDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};

std::filesystem::path WriteBytes(const std::filesystem::path& directory,
                                 const std::string& name,
                                 const std::string& content) {
  const std::filesystem::path path = directory / name;
  std::ofstream output(path, std::ios::binary);
  output.write(content.data(), static_cast<std::streamsize>(content.size()));
  output.close();
  return path;
}

void AppendU16BE(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

void AppendU16LE(std::string& out, std::uint16_t value) {
  out.push_back(static_cast<char>(value & 0xFF));
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
}

void AppendU32BE(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>((value >> 24) & 0xFF));
  out.push_back(static_cast<char>((value >> 16) & 0xFF));
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>(value & 0xFF));
}

void AppendU32LE(std::string& out, std::uint32_t value) {
  out.push_back(static_cast<char>(value & 0xFF));
  out.push_back(static_cast<char>((value >> 8) & 0xFF));
  out.push_back(static_cast<char>((value >> 16) & 0xFF));
  out.push_back(static_cast<char>((value >> 24) & 0xFF));
}

std::string SyncSafe32(std::uint32_t value) {
  std::string out;
  out.push_back(static_cast<char>((value >> 21) & 0x7F));
  out.push_back(static_cast<char>((value >> 14) & 0x7F));
  out.push_back(static_cast<char>((value >> 7) & 0x7F));
  out.push_back(static_cast<char>(value & 0x7F));
  return out;
}

std::string Utf16LeWithBom(const std::u16string& text) {
  std::string out;
  out.push_back(static_cast<char>(0xFF));
  out.push_back(static_cast<char>(0xFE));
  for (const char16_t unit : text) {
    out.push_back(static_cast<char>(unit & 0xFF));
    out.push_back(static_cast<char>((unit >> 8) & 0xFF));
  }
  return out;
}

std::string Utf16Be(const std::u16string& text) {
  std::string out;
  for (const char16_t unit : text) {
    out.push_back(static_cast<char>((unit >> 8) & 0xFF));
    out.push_back(static_cast<char>(unit & 0xFF));
  }
  return out;
}

// --- ID3 builders ----------------------------------------------------------

std::string Id3FrameV23(const std::string& id, const std::string& payload) {
  std::string out = id;
  AppendU32BE(out, static_cast<std::uint32_t>(payload.size()));
  AppendU16BE(out, 0);
  out += payload;
  return out;
}

std::string Id3FrameV24(const std::string& id, const std::string& payload) {
  std::string out = id;
  out += SyncSafe32(static_cast<std::uint32_t>(payload.size()));
  AppendU16BE(out, 0);
  out += payload;
  return out;
}

std::string Id3FrameV22(const std::string& id, const std::string& payload) {
  std::string out = id;
  const std::uint32_t size = static_cast<std::uint32_t>(payload.size());
  out.push_back(static_cast<char>((size >> 16) & 0xFF));
  out.push_back(static_cast<char>((size >> 8) & 0xFF));
  out.push_back(static_cast<char>(size & 0xFF));
  out += payload;
  return out;
}

std::string Id3Tag(int major, const std::string& body, int flags = 0) {
  std::string out = "ID3";
  out.push_back(static_cast<char>(major));
  out.push_back('\0');
  out.push_back(static_cast<char>(flags));
  out += SyncSafe32(static_cast<std::uint32_t>(body.size()));
  out += body;
  return out;
}

// --- MP4 builders ----------------------------------------------------------

std::string Mp4Box(const std::string& type, const std::string& payload) {
  std::string out;
  AppendU32BE(out, static_cast<std::uint32_t>(payload.size() + 8));
  out += type;
  out += payload;
  return out;
}

std::string Mp4FullBox(const std::string& type, std::uint8_t version,
                       std::uint32_t flags, const std::string& body) {
  std::string payload;
  payload.push_back(static_cast<char>(version));
  payload.push_back(static_cast<char>((flags >> 16) & 0xFF));
  payload.push_back(static_cast<char>((flags >> 8) & 0xFF));
  payload.push_back(static_cast<char>(flags & 0xFF));
  payload += body;
  return Mp4Box(type, payload);
}

std::string Mp4VisualSampleEntry(const std::string& fourcc,
                                 std::uint16_t width, std::uint16_t height) {
  std::string body;
  body.append(6, '\0');  // reserved
  AppendU16BE(body, 1);  // data_reference_index
  body.append(16, '\0');  // pre_defined + reserved + pre_defined[3]
  AppendU16BE(body, width);
  AppendU16BE(body, height);
  AppendU32BE(body, 0x00480000);  // horizresolution
  AppendU32BE(body, 0x00480000);  // vertresolution
  AppendU32BE(body, 0);           // reserved
  AppendU16BE(body, 1);           // frame_count
  body.append(32, '\0');          // compressorname
  AppendU16BE(body, 0x0018);      // depth
  AppendU16BE(body, 0xFFFF);      // pre_defined
  std::string entry;
  AppendU32BE(entry, static_cast<std::uint32_t>(body.size() + 8));
  entry += fourcc;
  entry += body;
  return entry;
}

std::string Mp4AudioSampleEntry(const std::string& fourcc) {
  std::string body;
  body.append(6, '\0');  // reserved
  AppendU16BE(body, 1);  // data_reference_index
  body.append(8, '\0');  // reserved
  AppendU16BE(body, 2);  // channelcount
  AppendU16BE(body, 16);  // samplesize
  AppendU16BE(body, 0);  // pre_defined
  AppendU16BE(body, 0);  // reserved
  AppendU32BE(body, 44100u << 16);  // samplerate (16.16 fixed)
  std::string entry;
  AppendU32BE(entry, static_cast<std::uint32_t>(body.size() + 8));
  entry += fourcc;
  entry += body;
  return entry;
}

std::string MakeMp4(const std::string& fourcc, std::uint16_t width,
                    std::uint16_t height, std::uint32_t durationMs,
                    std::uint32_t fps, bool moovAtEnd,
                    std::uint32_t creationTime = 0,
                    std::uint32_t modificationTime = 0,
                    const std::string& extraMoov = "") {
  static const std::uint32_t kMatrix[9] = {0x00010000, 0,         0,
                                           0,          0x00010000, 0,
                                           0,          0,          0x40000000};
  std::string mvhdBody;
  AppendU32BE(mvhdBody, creationTime);      // creation (seconds since 1904)
  AppendU32BE(mvhdBody, modificationTime);  // modification
  AppendU32BE(mvhdBody, 1000);  // timescale
  AppendU32BE(mvhdBody, durationMs);
  AppendU32BE(mvhdBody, 0x00010000);  // rate
  AppendU16BE(mvhdBody, 0x0100);      // volume
  mvhdBody.append(10, '\0');
  for (const std::uint32_t value : kMatrix) {
    AppendU32BE(mvhdBody, value);
  }
  mvhdBody.append(24, '\0');
  AppendU32BE(mvhdBody, 2);  // next_track_ID
  const std::string mvhd = Mp4FullBox("mvhd", 0, 0, mvhdBody);

  std::string tkhdBody;
  AppendU32BE(tkhdBody, 0);  // creation
  AppendU32BE(tkhdBody, 0);  // modification
  AppendU32BE(tkhdBody, 1);  // track_ID
  AppendU32BE(tkhdBody, 0);  // reserved
  AppendU32BE(tkhdBody, durationMs);
  tkhdBody.append(8, '\0');
  AppendU16BE(tkhdBody, 0);  // layer
  AppendU16BE(tkhdBody, 0);  // alternate_group
  AppendU16BE(tkhdBody, 0);  // volume
  AppendU16BE(tkhdBody, 0);  // reserved
  for (const std::uint32_t value : kMatrix) {
    AppendU32BE(tkhdBody, value);
  }
  AppendU32BE(tkhdBody, static_cast<std::uint32_t>(width) << 16);
  AppendU32BE(tkhdBody, static_cast<std::uint32_t>(height) << 16);
  const std::string tkhd = Mp4FullBox("tkhd", 0, 3, tkhdBody);

  std::string mdhdBody;
  AppendU32BE(mdhdBody, 0);  // creation
  AppendU32BE(mdhdBody, 0);  // modification
  AppendU32BE(mdhdBody, 90000);  // timescale
  AppendU32BE(mdhdBody, durationMs * 90);
  AppendU16BE(mdhdBody, 0x55C4);  // language "und"
  AppendU16BE(mdhdBody, 0);
  const std::string mdhd = Mp4FullBox("mdhd", 0, 0, mdhdBody);

  std::string hdlrBody;
  AppendU32BE(hdlrBody, 0);  // pre_defined
  hdlrBody += "vide";
  hdlrBody.append(12, '\0');
  hdlrBody.push_back('\0');  // empty name
  const std::string hdlr = Mp4FullBox("hdlr", 0, 0, hdlrBody);

  std::string stsdBody;
  AppendU32BE(stsdBody, 1);  // entry_count
  stsdBody += Mp4VisualSampleEntry(fourcc, width, height);
  const std::string stsd = Mp4FullBox("stsd", 0, 0, stsdBody);

  std::string sttsBody;
  AppendU32BE(sttsBody, 1);  // entry_count
  AppendU32BE(sttsBody, durationMs * fps / 1000);
  AppendU32BE(sttsBody, 90000 / fps);
  const std::string stts = Mp4FullBox("stts", 0, 0, sttsBody);

  const std::string stbl = Mp4Box("stbl", stsd + stts);
  const std::string minf = Mp4Box("minf", stbl);
  const std::string mdia = Mp4Box("mdia", mdhd + hdlr + minf);
  const std::string trak = Mp4Box("trak", tkhd + mdia);
  const std::string moov = Mp4Box("moov", mvhd + trak + extraMoov);

  std::string ftypPayload = "isom";
  AppendU32BE(ftypPayload, 0);
  ftypPayload += "isomiso2avc1mp41";
  const std::string ftyp = Mp4Box("ftyp", ftypPayload);
  const std::string mdat = Mp4Box("mdat", std::string(4096, '\xAB'));
  return moovAtEnd ? (ftyp + mdat + moov) : (ftyp + moov + mdat);
}

std::string MakeAudioMp4(std::uint32_t durationMs) {
  static const std::uint32_t kMatrix[9] = {0x00010000, 0,         0,
                                           0,          0x00010000, 0,
                                           0,          0,          0x40000000};
  std::string mvhdBody;
  AppendU32BE(mvhdBody, 0);
  AppendU32BE(mvhdBody, 0);
  AppendU32BE(mvhdBody, 1000);
  AppendU32BE(mvhdBody, durationMs);
  AppendU32BE(mvhdBody, 0x00010000);
  AppendU16BE(mvhdBody, 0x0100);
  mvhdBody.append(10, '\0');
  for (const std::uint32_t value : kMatrix) {
    AppendU32BE(mvhdBody, value);
  }
  mvhdBody.append(24, '\0');
  AppendU32BE(mvhdBody, 2);
  const std::string mvhd = Mp4FullBox("mvhd", 0, 0, mvhdBody);

  std::string tkhdBody;
  AppendU32BE(tkhdBody, 0);
  AppendU32BE(tkhdBody, 0);
  AppendU32BE(tkhdBody, 1);
  AppendU32BE(tkhdBody, 0);
  AppendU32BE(tkhdBody, durationMs);
  tkhdBody.append(8, '\0');
  AppendU16BE(tkhdBody, 0);
  AppendU16BE(tkhdBody, 0);
  AppendU16BE(tkhdBody, 0);
  AppendU16BE(tkhdBody, 0);
  for (const std::uint32_t value : kMatrix) {
    AppendU32BE(tkhdBody, value);
  }
  AppendU32BE(tkhdBody, 0);  // width
  AppendU32BE(tkhdBody, 0);  // height
  const std::string tkhd = Mp4FullBox("tkhd", 0, 3, tkhdBody);

  std::string mdhdBody;
  AppendU32BE(mdhdBody, 0);
  AppendU32BE(mdhdBody, 0);
  AppendU32BE(mdhdBody, 44100);
  AppendU32BE(mdhdBody, durationMs * 441 / 10);
  AppendU16BE(mdhdBody, 0x55C4);
  AppendU16BE(mdhdBody, 0);
  const std::string mdhd = Mp4FullBox("mdhd", 0, 0, mdhdBody);

  std::string hdlrBody;
  AppendU32BE(hdlrBody, 0);
  hdlrBody += "soun";
  hdlrBody.append(12, '\0');
  hdlrBody.push_back('\0');
  const std::string hdlr = Mp4FullBox("hdlr", 0, 0, hdlrBody);

  std::string stsdBody;
  AppendU32BE(stsdBody, 1);
  stsdBody += Mp4AudioSampleEntry("mp4a");
  const std::string stsd = Mp4FullBox("stsd", 0, 0, stsdBody);

  std::string sttsBody;
  AppendU32BE(sttsBody, 1);
  AppendU32BE(sttsBody, 1);
  AppendU32BE(sttsBody, 1024);
  const std::string stts = Mp4FullBox("stts", 0, 0, sttsBody);

  const std::string stbl = Mp4Box("stbl", stsd + stts);
  const std::string minf = Mp4Box("minf", stbl);
  const std::string mdia = Mp4Box("mdia", mdhd + hdlr + minf);
  const std::string trak = Mp4Box("trak", tkhd + mdia);
  const std::string moov = Mp4Box("moov", mvhd + trak);

  std::string ftypPayload = "M4A ";
  AppendU32BE(ftypPayload, 0);
  ftypPayload += "M4A mp42isom";
  const std::string ftyp = Mp4Box("ftyp", ftypPayload);
  const std::string mdat = Mp4Box("mdat", std::string(256, '\x11'));
  return ftyp + moov + mdat;
}

// --- Matroska builders -----------------------------------------------------

std::string EbmlId(std::uint32_t id) {
  std::string out;
  if (id <= 0xFF) {
    out.push_back(static_cast<char>(id));
  } else if (id <= 0xFFFF) {
    out.push_back(static_cast<char>((id >> 8) & 0xFF));
    out.push_back(static_cast<char>(id & 0xFF));
  } else if (id <= 0xFFFFFF) {
    out.push_back(static_cast<char>((id >> 16) & 0xFF));
    out.push_back(static_cast<char>((id >> 8) & 0xFF));
    out.push_back(static_cast<char>(id & 0xFF));
  } else {
    out.push_back(static_cast<char>((id >> 24) & 0xFF));
    out.push_back(static_cast<char>((id >> 16) & 0xFF));
    out.push_back(static_cast<char>((id >> 8) & 0xFF));
    out.push_back(static_cast<char>(id & 0xFF));
  }
  return out;
}

std::string EbmlSize(std::uint64_t size) {
  std::string out;
  out.push_back(static_cast<char>(0x01));  // 8-byte size vint
  for (int shift = 48; shift >= 0; shift -= 8) {
    out.push_back(static_cast<char>((size >> shift) & 0xFF));
  }
  return out;
}

std::string EbmlElement(std::uint32_t id, const std::string& payload) {
  return EbmlId(id) + EbmlSize(payload.size()) + payload;
}

std::string EbmlUInt(std::uint64_t value) {
  std::string out;
  bool started = false;
  for (int shift = 56; shift >= 0; shift -= 8) {
    const std::uint8_t byte =
        static_cast<std::uint8_t>((value >> shift) & 0xFF);
    if (byte != 0 || started || shift == 0) {
      out.push_back(static_cast<char>(byte));
      started = true;
    }
  }
  return out;
}

std::string EbmlFloat64(double value) {
  std::uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  std::string out;
  for (int shift = 56; shift >= 0; shift -= 8) {
    out.push_back(static_cast<char>((bits >> shift) & 0xFF));
  }
  return out;
}

std::string MakeMkv(std::uint32_t width, std::uint32_t height,
                    double durationSeconds, std::uint64_t defaultDurationNs,
                    const std::string& codecId, bool clusterFirst) {
  const std::string ebmlHeader = EbmlElement(
      0x1A45DFA3,
      EbmlElement(0x4286, EbmlUInt(1)) + EbmlElement(0x42F7, EbmlUInt(1)) +
          EbmlElement(0x42F2, EbmlUInt(4)) + EbmlElement(0x42F3, EbmlUInt(8)) +
          EbmlElement(0x4282, "matroska") + EbmlElement(0x4287, EbmlUInt(4)) +
          EbmlElement(0x4285, EbmlUInt(2)));
  const std::string info = EbmlElement(
      0x1549A966,
      EbmlElement(0x2AD7B1, EbmlUInt(1000000)) +
          EbmlElement(0x4489, EbmlFloat64(durationSeconds * 1000.0)) +
          EbmlElement(0x4D80, "RenameHubTest") +
          EbmlElement(0x5741, "RenameHubTest"));
  std::string trackEntryBody;
  trackEntryBody += EbmlElement(0xD7, EbmlUInt(1));  // TrackNumber
  trackEntryBody += EbmlElement(0x73C5, EbmlUInt(1));  // TrackUID
  trackEntryBody += EbmlElement(0x83, EbmlUInt(1));    // TrackType video
  trackEntryBody += EbmlElement(0x86, codecId);
  if (defaultDurationNs > 0) {
    trackEntryBody += EbmlElement(0x23E383, EbmlUInt(defaultDurationNs));
  }
  trackEntryBody += EbmlElement(
      0xE0, EbmlElement(0xB0, EbmlUInt(width)) +
                EbmlElement(0xBA, EbmlUInt(height)));
  const std::string tracks =
      EbmlElement(0x1654AE6B, EbmlElement(0xAE, trackEntryBody));
  const std::string cluster =
      EbmlElement(0x1F43B675, std::string(32, '\xAB'));
  const std::string segmentPayload =
      clusterFirst ? (cluster + info + tracks) : (info + tracks + cluster);
  return ebmlHeader + EbmlElement(0x18538067, segmentPayload);
}

// --- Font builders ---------------------------------------------------------

struct FontNameRecord {
  std::uint16_t platformId;
  std::uint16_t encodingId;
  std::uint16_t languageId;
  std::uint16_t nameId;
  std::string bytes;
};

std::string BuildNameTable(const std::vector<FontNameRecord>& records) {
  std::string strings;
  std::string table;
  AppendU16BE(table, 0);  // format
  AppendU16BE(table, static_cast<std::uint16_t>(records.size()));
  AppendU16BE(table,
              static_cast<std::uint16_t>(6 + 12 * records.size()));
  for (const FontNameRecord& record : records) {
    AppendU16BE(table, record.platformId);
    AppendU16BE(table, record.encodingId);
    AppendU16BE(table, record.languageId);
    AppendU16BE(table, record.nameId);
    AppendU16BE(table, static_cast<std::uint16_t>(record.bytes.size()));
    AppendU16BE(table, static_cast<std::uint16_t>(strings.size()));
    strings += record.bytes;
  }
  return table + strings;
}

std::string BuildSfnt(const std::string& nameTable,
                      std::uint32_t nameTableOffset = 28) {
  std::string out;
  AppendU32BE(out, 0x00010000);  // sfnt version
  AppendU16BE(out, 1);           // numTables
  AppendU16BE(out, 16);          // searchRange
  AppendU16BE(out, 0);           // entrySelector
  AppendU16BE(out, 0);           // rangeShift
  out += "name";
  AppendU32BE(out, 0);   // checksum (not validated)
  AppendU32BE(out, nameTableOffset);
  AppendU32BE(out, static_cast<std::uint32_t>(nameTable.size()));
  out += nameTable;
  return out;
}

std::string BuildTtc(const std::string& nameTable) {
  std::string out = "ttcf";
  AppendU32BE(out, 0x00010000);  // version
  AppendU32BE(out, 1);           // numFonts
  AppendU32BE(out, 16);          // offset of first font
  // In a TTC, table offsets are relative to the start of the whole file.
  out += BuildSfnt(nameTable, 16 + 28);
  return out;
}

// --- EXIF builders ---------------------------------------------------------

void AppendExifU16(std::string& out, std::uint16_t value, bool littleEndian) {
  if (littleEndian) {
    AppendU16LE(out, value);
  } else {
    AppendU16BE(out, value);
  }
}

void AppendExifU32(std::string& out, std::uint32_t value, bool littleEndian) {
  if (littleEndian) {
    AppendU32LE(out, value);
  } else {
    AppendU32BE(out, value);
  }
}

void AppendIfdEntry(std::string& out, std::uint16_t tag, std::uint16_t type,
                    std::uint32_t count, std::uint32_t value,
                    bool littleEndian = true) {
  AppendExifU16(out, tag, littleEndian);
  AppendExifU16(out, type, littleEndian);
  AppendExifU32(out, count, littleEndian);
  AppendExifU32(out, value, littleEndian);
}

// Writes an IFD entry whose value fits into the four-byte value field
// (TIFF stores such values inline instead of as an offset).
void AppendIfdEntryInline(std::string& out, std::uint16_t tag,
                          std::uint16_t type, std::uint32_t count,
                          const std::string& value, bool littleEndian) {
  AppendExifU16(out, tag, littleEndian);
  AppendExifU16(out, type, littleEndian);
  AppendExifU32(out, count, littleEndian);
  std::string padded = value;
  padded.resize(4, '\0');
  out += padded;
}

std::string MakeExifTiff(const std::string& latitudeRef,
                         const std::string& longitudeRef,
                         const std::uint32_t latitudeDms[3][2],
                         const std::uint32_t longitudeDms[3][2],
                         const std::string& make = "TestCam",
                         const std::string& model = "Model X",
                         const std::string& dateTimeOriginal =
                             "2024:05:01 10:20:30",
                         std::uint32_t width = 4032,
                         std::uint32_t height = 3024,
                         bool littleEndian = true) {
  // TIFF layout:
  //   header (8) -> IFD0 (54) -> make -> model -> Exif IFD (42) -> date ->
  //   GPS IFD (54) -> latitude rationals (24) -> longitude rationals (24).
  const bool makeInline = make.size() + 1 <= 4;
  const bool modelInline = model.size() + 1 <= 4;
  const std::size_t makeBytes = makeInline ? 0 : make.size() + 1;
  const std::size_t modelBytes = modelInline ? 0 : model.size() + 1;
  const std::size_t makeOffset = 62;
  const std::size_t modelOffset = makeOffset + makeBytes;
  const std::size_t exifIfdOffset = modelOffset + modelBytes;
  const std::size_t exifIfdSize = 2 + 3 * 12 + 4;
  const std::size_t dateOffset = exifIfdOffset + exifIfdSize;
  const std::size_t gpsIfdOffset = dateOffset + dateTimeOriginal.size() + 1;
  const std::size_t gpsIfdSize = 2 + 4 * 12 + 4;
  const std::size_t latitudeOffset = gpsIfdOffset + gpsIfdSize;
  const std::size_t longitudeOffset = latitudeOffset + 24;

  std::string out;
  out += littleEndian ? "II" : "MM";
  AppendExifU16(out, 42, littleEndian);
  AppendExifU32(out, 8, littleEndian);
  // IFD0: Make, Model, ExifIFD pointer, GPS IFD pointer.
  AppendExifU16(out, 4, littleEndian);
  if (makeInline) {
    AppendIfdEntryInline(out, 0x010F, 2,
                         static_cast<std::uint32_t>(make.size() + 1), make,
                         littleEndian);
  } else {
    AppendIfdEntry(out, 0x010F, 2,
                   static_cast<std::uint32_t>(make.size() + 1),
                   static_cast<std::uint32_t>(makeOffset), littleEndian);
  }
  if (modelInline) {
    AppendIfdEntryInline(out, 0x0110, 2,
                         static_cast<std::uint32_t>(model.size() + 1), model,
                         littleEndian);
  } else {
    AppendIfdEntry(out, 0x0110, 2,
                   static_cast<std::uint32_t>(model.size() + 1),
                   static_cast<std::uint32_t>(modelOffset), littleEndian);
  }
  AppendIfdEntry(out, 0x8769, 4, 1,
                 static_cast<std::uint32_t>(exifIfdOffset), littleEndian);
  AppendIfdEntry(out, 0x8825, 4, 1,
                 static_cast<std::uint32_t>(gpsIfdOffset), littleEndian);
  AppendExifU32(out, 0, littleEndian);
  if (!makeInline) {
    out += make;
    out.push_back('\0');
  }
  if (!modelInline) {
    out += model;
    out.push_back('\0');
  }
  // Exif IFD: DateTimeOriginal, PixelXDimension, PixelYDimension.
  AppendExifU16(out, 3, littleEndian);
  AppendIfdEntry(out, 0x9003, 2,
                 static_cast<std::uint32_t>(dateTimeOriginal.size() + 1),
                 static_cast<std::uint32_t>(dateOffset), littleEndian);
  AppendIfdEntry(out, 0xA002, 4, 1, width, littleEndian);
  AppendIfdEntry(out, 0xA003, 4, 1, height, littleEndian);
  AppendExifU32(out, 0, littleEndian);
  out += dateTimeOriginal;
  out.push_back('\0');
  // GPS IFD: LatitudeRef, Latitude, LongitudeRef, Longitude.
  AppendExifU16(out, 4, littleEndian);
  AppendIfdEntryInline(out, 0x0001, 2, 2,
                       latitudeRef.empty() ? "N" : latitudeRef.substr(0, 1),
                       littleEndian);
  AppendIfdEntry(out, 0x0002, 5, 3,
                 static_cast<std::uint32_t>(latitudeOffset), littleEndian);
  AppendIfdEntryInline(out, 0x0003, 2, 2,
                       longitudeRef.empty() ? "E" : longitudeRef.substr(0, 1),
                       littleEndian);
  AppendIfdEntry(out, 0x0004, 5, 3,
                 static_cast<std::uint32_t>(longitudeOffset), littleEndian);
  AppendExifU32(out, 0, littleEndian);
  for (int index = 0; index < 3; ++index) {
    AppendExifU32(out, latitudeDms[index][0], littleEndian);
    AppendExifU32(out, latitudeDms[index][1], littleEndian);
  }
  for (int index = 0; index < 3; ++index) {
    AppendExifU32(out, longitudeDms[index][0], littleEndian);
    AppendExifU32(out, longitudeDms[index][1], littleEndian);
  }
  if (out.size() != longitudeOffset + 24) {
    return {};
  }
  return out;
}

std::string WrapJpegExif(const std::string& tiff) {
  std::string out;
  out.push_back(static_cast<char>(0xFF));
  out.push_back(static_cast<char>(0xD8));
  out.push_back(static_cast<char>(0xFF));
  out.push_back(static_cast<char>(0xE1));
  AppendU16BE(out, static_cast<std::uint16_t>(2 + 6 + tiff.size()));
  out += "Exif";
  out.push_back('\0');
  out.push_back('\0');
  out += tiff;
  out.push_back(static_cast<char>(0xFF));
  out.push_back(static_cast<char>(0xD9));
  return out;
}

std::string WrapPngExif(const std::string& tiff) {
  std::string out;
  static const unsigned char kSignature[8] = {0x89, 'P',  'N',  'G',
                                              0x0D, 0x0A, 0x1A, 0x0A};
  out.append(reinterpret_cast<const char*>(kSignature), 8);
  AppendU32BE(out, static_cast<std::uint32_t>(tiff.size()));
  out += "eXIf";
  out += tiff;
  AppendU32BE(out, 0);  // CRC (not validated by the reader)
  AppendU32BE(out, 0);
  out += "IEND";
  AppendU32BE(out, 0);
  return out;
}

void AppendU64LE(std::string& out, std::uint64_t value) {
  for (int index = 0; index < 8; ++index) {
    out.push_back(static_cast<char>((value >> (index * 8)) & 0xFF));
  }
}

// --- XMP / IPTC builders ---------------------------------------------------

std::string XmpPacket(const std::string& descriptionAttributes,
                      const std::string& body) {
  std::string out =
      "<?xpacket begin=\"\xEF\xBB\xBF\" "
      "id=\"W5M0MpCehiHzreSzNTczkc9d\"?>"
      "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"><rdf:RDF "
      "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">"
      "<rdf:Description rdf:about=\"\" "
      "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
      "xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\" "
      "xmlns:exif=\"http://ns.adobe.com/exif/1.0/\" "
      "xmlns:tiff=\"http://ns.adobe.com/tiff/1.0/\" "
      "xmlns:photoshop=\"http://ns.adobe.com/photoshop/1.0/\"";
  if (!descriptionAttributes.empty()) {
    out += " ";
    out += descriptionAttributes;
  }
  out += ">";
  out += body;
  out += "</rdf:Description></rdf:RDF></x:xmpmeta>"
         "<?xpacket end=\"w\"?>";
  return out;
}

std::string WrapJpegXmp(const std::string& xmp) {
  std::string out;
  out.push_back(static_cast<char>(0xFF));
  out.push_back(static_cast<char>(0xD8));
  out.push_back(static_cast<char>(0xFF));
  out.push_back(static_cast<char>(0xE1));
  AppendU16BE(out, static_cast<std::uint16_t>(2 + 29 + xmp.size()));
  out += "http://ns.adobe.com/xap/1.0/";
  out.push_back('\0');
  out += xmp;
  out.push_back(static_cast<char>(0xFF));
  out.push_back(static_cast<char>(0xD9));
  return out;
}

std::string IptcDataset(int record, int dataset, const std::string& value,
                        bool extendedLength = false) {
  std::string out;
  out.push_back(static_cast<char>(0x1C));
  out.push_back(static_cast<char>(record));
  out.push_back(static_cast<char>(dataset));
  if (extendedLength) {
    AppendU16BE(out, 0x8001);
    out.push_back(static_cast<char>(value.size()));
  } else {
    AppendU16BE(out, static_cast<std::uint16_t>(value.size()));
  }
  out += value;
  return out;
}

std::string WrapJpegIptc(const std::string& iptc) {
  std::string irb = "8BIM";
  AppendU16BE(irb, 0x0404);
  AppendU16BE(irb, 0);  // Empty Pascal name (length byte + pad byte).
  AppendU32BE(irb, static_cast<std::uint32_t>(iptc.size()));
  irb += iptc;
  if ((iptc.size() & 1u) != 0) {
    irb.push_back('\0');
  }
  std::string payload = "Photoshop 3.0";
  payload.push_back('\0');
  payload += irb;
  std::string out;
  out.push_back(static_cast<char>(0xFF));
  out.push_back(static_cast<char>(0xD8));
  out.push_back(static_cast<char>(0xFF));
  out.push_back(static_cast<char>(0xED));
  AppendU16BE(out, static_cast<std::uint16_t>(2 + payload.size()));
  out += payload;
  out.push_back(static_cast<char>(0xFF));
  out.push_back(static_cast<char>(0xD9));
  return out;
}

std::string MakeTiffWithXmpIptc(const std::string& xmp,
                                const std::string& iptc) {
  const std::uint16_t count = 2;
  const std::size_t dataStart = 8 + 2 + static_cast<std::size_t>(count) * 12 + 4;
  const std::size_t xmpOffset = dataStart;
  const std::size_t iptcOffset = dataStart + xmp.size();
  std::string out;
  out += "II";
  AppendU16LE(out, 42);
  AppendU32LE(out, 8);
  AppendU16LE(out, count);
  AppendIfdEntry(out, 0x02BC, 1, static_cast<std::uint32_t>(xmp.size()),
                 static_cast<std::uint32_t>(xmpOffset), true);
  AppendIfdEntry(out, 0x83BB, 7, static_cast<std::uint32_t>(iptc.size()),
                 static_cast<std::uint32_t>(iptcOffset), true);
  AppendU32LE(out, 0);
  out += xmp;
  out += iptc;
  return out;
}

std::string PngItxtPayload(const std::string& keyword, const std::string& text,
                           bool compressed = false) {
  std::string out = keyword;
  out.push_back('\0');
  out.push_back(static_cast<char>(compressed ? 1 : 0));
  out.push_back('\0');  // compression method
  out.push_back('\0');  // language tag
  out.push_back('\0');  // translated keyword
  out += text;
  return out;
}

std::string PngTextPayload(const std::string& keyword, const std::string& text) {
  std::string out = keyword;
  out.push_back('\0');
  out += text;
  return out;
}

std::string MakePng(
    const std::vector<std::pair<std::string, std::string>>& chunks) {
  static const unsigned char kSignature[8] = {0x89, 'P',  'N',  'G',
                                              0x0D, 0x0A, 0x1A, 0x0A};
  std::string out;
  out.append(reinterpret_cast<const char*>(kSignature), 8);
  for (const auto& chunk : chunks) {
    AppendU32BE(out, static_cast<std::uint32_t>(chunk.second.size()));
    out += chunk.first;
    out += chunk.second;
    AppendU32BE(out, 0);  // CRC (not validated by the reader)
  }
  AppendU32BE(out, 0);
  out += "IEND";
  AppendU32BE(out, 0);
  return out;
}

std::string WrapWebpXmp(const std::string& xmp) {
  std::string chunk = "XMP ";
  AppendU32LE(chunk, static_cast<std::uint32_t>(xmp.size()));
  chunk += xmp;
  if ((xmp.size() & 1u) != 0) {
    chunk.push_back('\0');
  }
  std::string out = "RIFF";
  AppendU32LE(out, static_cast<std::uint32_t>(4 + chunk.size()));
  out += "WEBP";
  out += chunk;
  return out;
}

// --- FLAC / OGG / MP3 builders --------------------------------------------

std::string FlacBlock(int type, bool last, const std::string& payload) {
  std::string out;
  out.push_back(static_cast<char>((last ? 0x80 : 0) | (type & 0x7F)));
  out.push_back(static_cast<char>((payload.size() >> 16) & 0xFF));
  out.push_back(static_cast<char>((payload.size() >> 8) & 0xFF));
  out.push_back(static_cast<char>(payload.size() & 0xFF));
  out += payload;
  return out;
}

std::string FlacStreamInfo(std::uint32_t sampleRate,
                           std::uint64_t totalSamples,
                           std::uint8_t channels = 2,
                           std::uint8_t bitsPerSample = 16) {
  std::string payload(34, '\0');
  payload[0] = 0x10;
  payload[1] = 0x00;  // min block size 4096
  payload[2] = 0x10;
  payload[3] = 0x00;  // max block size 4096
  const std::uint64_t packed =
      (static_cast<std::uint64_t>(sampleRate & 0xFFFFF) << 44) |
      (static_cast<std::uint64_t>(channels - 1) << 41) |
      (static_cast<std::uint64_t>(bitsPerSample - 1) << 36) |
      (totalSamples & 0xFFFFFFFFFULL);
  for (int index = 0; index < 8; ++index) {
    payload[10 + index] =
        static_cast<char>((packed >> (56 - index * 8)) & 0xFF);
  }
  return payload;
}

std::string VorbisCommentBlock(
    const std::string& vendor,
    const std::vector<std::pair<std::string, std::string>>& comments) {
  std::string out;
  AppendU32LE(out, static_cast<std::uint32_t>(vendor.size()));
  out += vendor;
  AppendU32LE(out, static_cast<std::uint32_t>(comments.size()));
  for (const auto& comment : comments) {
    const std::string entry = comment.first + "=" + comment.second;
    AppendU32LE(out, static_cast<std::uint32_t>(entry.size()));
    out += entry;
  }
  return out;
}

std::string OggPage(std::uint8_t headerType, std::uint64_t granule,
                    std::uint32_t serial, std::uint32_t sequence,
                    const std::string& packet) {
  std::string segments;
  std::string data;
  std::size_t position = 0;
  while (position < packet.size()) {
    const std::size_t chunk = std::min<std::size_t>(255, packet.size() - position);
    segments.push_back(static_cast<char>(chunk));
    data.append(packet, position, chunk);
    position += chunk;
  }
  if (packet.empty() || (packet.size() % 255) == 0) {
    segments.push_back(0);
  }
  std::string out = "OggS";
  out.push_back('\0');  // version
  out.push_back(static_cast<char>(headerType));
  AppendU64LE(out, granule);
  AppendU32LE(out, serial);
  AppendU32LE(out, sequence);
  AppendU32LE(out, 0);  // CRC (not validated by the reader)
  out.push_back(static_cast<char>(segments.size()));
  out += segments;
  out += data;
  return out;
}

std::string OggVorbisIdent(std::uint32_t sampleRate, std::uint8_t channels = 2) {
  std::string out("\x01vorbis", 7);
  AppendU32LE(out, 0);  // vorbis version
  out.push_back(static_cast<char>(channels));
  AppendU32LE(out, sampleRate);
  AppendU32LE(out, 0);       // bitrate maximum
  AppendU32LE(out, 128000);  // bitrate nominal
  AppendU32LE(out, 0);       // bitrate minimum
  out.push_back(static_cast<char>(0xB8));  // blocksize
  out.push_back(1);                        // framing flag
  return out;
}

std::string OggVorbisComment(
    const std::vector<std::pair<std::string, std::string>>& comments) {
  std::string out("\x03vorbis", 7);
  out += VorbisCommentBlock("RenameHubTest", comments);
  return out;
}

std::string OggOpusHead(std::uint16_t preSkip = 312) {
  std::string out = "OpusHead";
  out.push_back(1);  // version
  out.push_back(2);  // channels
  AppendU16LE(out, preSkip);
  AppendU32LE(out, 48000);  // input sample rate
  AppendU16LE(out, 0);      // output gain
  out.push_back(0);         // mapping family
  return out;
}

std::string OggOpusTags(
    const std::vector<std::pair<std::string, std::string>>& comments) {
  std::string out = "OpusTags";
  out += VorbisCommentBlock("RenameHubTest", comments);
  return out;
}

std::string Mp3Frame(std::uint32_t header, std::size_t frameSize) {
  std::string out;
  AppendU32BE(out, header);
  out.resize(frameSize, '\0');
  return out;
}

std::string Mp3Frames(std::uint32_t header, std::size_t frameSize, int count) {
  std::string out;
  for (int index = 0; index < count; ++index) {
    out += Mp3Frame(header, frameSize);
  }
  return out;
}

std::string Mp3XingFirstFrame(std::uint32_t header, std::size_t frameSize,
                              std::uint32_t frameCount) {
  std::string frame = Mp3Frame(header, frameSize);
  frame.replace(36, 4, "Xing");
  std::string fields;
  AppendU32BE(fields, 1);  // flags: frames field present
  AppendU32BE(fields, frameCount);
  frame.replace(40, 8, fields);
  return frame;
}

std::string Mp3VbriFirstFrame(std::uint32_t header, std::size_t frameSize,
                              std::uint32_t frameCount) {
  std::string frame = Mp3Frame(header, frameSize);
  frame.replace(36, 4, "VBRI");
  std::string fields;
  AppendU16BE(fields, 1);  // version
  AppendU16BE(fields, 0);  // delay
  AppendU16BE(fields, 0);  // quality
  AppendU32BE(fields, 0);  // bytes
  AppendU32BE(fields, frameCount);
  frame.replace(40, 14, fields);
  return frame;
}

std::string Mp3Id3v1(const std::string& title, const std::string& artist) {
  std::string tag(128, '\0');
  std::memcpy(tag.data(), "TAG", 3);
  std::memcpy(tag.data() + 3, title.data(), std::min<std::size_t>(title.size(), 30));
  std::memcpy(tag.data() + 33, artist.data(),
              std::min<std::size_t>(artist.size(), 30));
  return tag;
}

// --- MP4 / MKV metadata builders ------------------------------------------

constexpr std::uint32_t kMp4Creation20240501 = 3797403630u;  // 2024-05-01 10:20:30Z
constexpr std::uint32_t kMp4Modification20240502 = 3797493691u;  // 2024-05-02 11:21:31Z
constexpr std::int64_t kMkvDate20240501Ns = 736251630000000000LL;

const std::string kMp4TitleType = std::string("\xA9" "nam", 4);
const std::string kMp4ArtistType = std::string("\xA9" "ART", 4);
const std::string kMp4AlbumType = std::string("\xA9" "alb", 4);
const std::string kMp4DayType = std::string("\xA9" "day", 4);
const std::string kMp4CommentType = std::string("\xA9" "cmt", 4);

std::string Mp4DataBox(std::uint32_t dataType, const std::string& value) {
  std::string payload;
  AppendU32BE(payload, dataType);
  AppendU32BE(payload, 0);  // locale
  payload += value;
  return Mp4Box("data", payload);
}

std::string Mp4ItunesItem(const std::string& type, const std::string& value) {
  return Mp4Box(type, Mp4DataBox(1, value));
}

std::string Mp4TrknItem(std::uint16_t track, std::uint16_t total) {
  std::string value;
  AppendU16BE(value, 0);
  AppendU16BE(value, track);
  AppendU16BE(value, total);
  AppendU16BE(value, 0);
  return Mp4Box("trkn", Mp4DataBox(0, value));
}

std::string Mp4ItunesUdta() {
  std::string hdlrBody;
  AppendU32BE(hdlrBody, 0);
  hdlrBody += "mdir";
  hdlrBody.append(12, '\0');
  hdlrBody.push_back('\0');
  const std::string hdlr = Mp4FullBox("hdlr", 0, 0, hdlrBody);
  std::string ilst;
  ilst += Mp4ItunesItem(kMp4TitleType, "MP4 Title");
  ilst += Mp4ItunesItem(kMp4ArtistType, "MP4 Artist");
  ilst += Mp4ItunesItem(kMp4AlbumType, "MP4 Album");
  ilst += Mp4ItunesItem(kMp4DayType, "2024-05-01T10:20:30Z");
  ilst += Mp4ItunesItem(kMp4CommentType, "MP4 Comment");
  ilst += Mp4ItunesItem("cprt", "MP4 (c)");
  ilst += Mp4TrknItem(3, 12);
  const std::string meta =
      Mp4FullBox("meta", 0, 0, hdlr + Mp4Box("ilst", ilst));
  return Mp4Box("udta", meta);
}

std::string Mp4QuickTimeTextAtom(const std::string& type,
                                 const std::string& text) {
  std::string payload;
  AppendU16BE(payload, static_cast<std::uint16_t>(text.size()));
  AppendU16BE(payload, 0);  // language
  payload += text;
  return Mp4Box(type, payload);
}

std::string Mp4MovUdta() {
  std::string udta;
  udta += Mp4QuickTimeTextAtom(kMp4TitleType, "MOV Title");
  udta += Mp4QuickTimeTextAtom(kMp4ArtistType, "MOV Author");
  udta += Mp4QuickTimeTextAtom(kMp4DayType, "2019-03-04");
  udta += Mp4QuickTimeTextAtom(kMp4CommentType, "MOV Comment");
  udta += Mp4QuickTimeTextAtom("cprt", "MOV (c)");
  return Mp4Box("udta", udta);
}

std::string MkvSimpleTag(const std::string& name, const std::string& value) {
  return EbmlElement(
      0x67C8, EbmlElement(0x45A3, name) + EbmlElement(0x4487, value));
}

std::string MkvTagsElement(
    const std::vector<std::pair<std::string, std::string>>& tags) {
  std::string body;
  for (const auto& tag : tags) {
    body += MkvSimpleTag(tag.first, tag.second);
  }
  return EbmlElement(0x1254C367, EbmlElement(0x7373, body));
}

std::string MakeMkvWithMetadata(
    std::uint32_t width, std::uint32_t height, double durationSeconds,
    std::uint64_t defaultDurationNs, const std::string& codecId,
    const std::string& infoTitle, bool includeDate, std::int64_t dateUtcNs,
    const std::vector<std::pair<std::string, std::string>>& tags,
    bool includeCluster = true) {
  const std::string ebmlHeader = EbmlElement(
      0x1A45DFA3,
      EbmlElement(0x4286, EbmlUInt(1)) + EbmlElement(0x42F7, EbmlUInt(1)) +
          EbmlElement(0x42F2, EbmlUInt(4)) + EbmlElement(0x42F3, EbmlUInt(8)) +
          EbmlElement(0x4282, "matroska") + EbmlElement(0x4287, EbmlUInt(4)) +
          EbmlElement(0x4285, EbmlUInt(2)));
  std::string infoBody =
      EbmlElement(0x2AD7B1, EbmlUInt(1000000)) +
      EbmlElement(0x4489, EbmlFloat64(durationSeconds * 1000.0));
  if (!infoTitle.empty()) {
    infoBody += EbmlElement(0x7BA9, infoTitle);
  }
  if (includeDate) {
    infoBody +=
        EbmlElement(0x4461, EbmlUInt(static_cast<std::uint64_t>(dateUtcNs)));
  }
  infoBody += EbmlElement(0x4D80, "RenameHubTest") +
              EbmlElement(0x5741, "RenameHubTest");
  const std::string info = EbmlElement(0x1549A966, infoBody);
  std::string trackEntryBody;
  trackEntryBody += EbmlElement(0xD7, EbmlUInt(1));
  trackEntryBody += EbmlElement(0x73C5, EbmlUInt(1));
  trackEntryBody += EbmlElement(0x83, EbmlUInt(1));
  trackEntryBody += EbmlElement(0x86, codecId);
  if (defaultDurationNs > 0) {
    trackEntryBody += EbmlElement(0x23E383, EbmlUInt(defaultDurationNs));
  }
  trackEntryBody += EbmlElement(
      0xE0, EbmlElement(0xB0, EbmlUInt(width)) +
                EbmlElement(0xBA, EbmlUInt(height)));
  const std::string tracks =
      EbmlElement(0x1654AE6B, EbmlElement(0xAE, trackEntryBody));
  std::string segmentPayload = info + tracks;
  if (!tags.empty()) {
    segmentPayload += MkvTagsElement(tags);
  }
  if (includeCluster) {
    segmentPayload += EbmlElement(0x1F43B675, std::string(32, '\xAB'));
  }
  return ebmlHeader + EbmlElement(0x18538067, segmentPayload);
}

}  // namespace

TEST_CASE("ID3v2.3 audio tags: UTF-16, UTF-16BE and Latin-1") {
  TempDirectory temp;
  std::string frames;
  // Unknown frame larger than 127 bytes exercises the 32-bit frame size.
  frames += Id3FrameV23("TXXX", std::string(1, '\0') + "pad=" +
                                    std::string(200, 'x'));
  frames += Id3FrameV23("TIT2", std::string(1, '\x01') +
                                    Utf16LeWithBom(u"测试😀歌曲"));
  frames += Id3FrameV23("TPE1", std::string(1, '\x00') + "Beyonc\xE9");
  frames += Id3FrameV23("TALB", std::string(1, '\x02') + Utf16Be(u"专辑名"));
  frames += Id3FrameV23("TRCK", std::string(1, '\x00') + "3/12");
  frames += Id3FrameV23("TYER", std::string(1, '\x00') + "2024");
  std::string content = Id3Tag(3, frames);
  content.append(417, '\0');  // Fake MPEG audio frames after the tag.
  const auto path = WriteBytes(temp.path, "song-v23.mp3", content);
  MetadataInfo info;
  REQUIRE(ReadMetadata(path, info));
  CHECK(info.title == "测试😀歌曲");
  CHECK(info.artist == "Beyoncé");
  CHECK(info.author == "Beyoncé");
  CHECK(info.album == "专辑名");
  CHECK(info.track == "3/12");
  CHECK(info.year == "2024");
}

TEST_CASE("ID3v2.4 audio tags: UTF-8 and syncsafe sizes") {
  TempDirectory temp;
  std::string frames;
  // Both the tag and this unknown frame exceed 127 bytes, exercising syncsafe
  // multi-byte sizes.
  frames += Id3FrameV24("TXXX", std::string(1, '\x03') + "pad=" +
                                    std::string(160, 'y'));
  frames += Id3FrameV24("TIT2", std::string(1, '\x03') + "夜曲");
  frames += Id3FrameV24("TPE1", std::string(1, '\x03') + "周杰伦" +
                                    std::string(1, '\0') + "费玉清");
  frames += Id3FrameV24("TALB", std::string(1, '\x03') + "十一月的萧邦");
  frames += Id3FrameV24("TRCK", std::string(1, '\x03') + "2/10");
  frames += Id3FrameV24("TDRC", std::string(1, '\x03') + "2005-11-01");
  const auto path = WriteBytes(temp.path, "song-v24.mp3", Id3Tag(4, frames));
  MetadataInfo info;
  REQUIRE(ReadMetadata(path, info));
  CHECK(info.title == "夜曲");
  CHECK(info.artist == "周杰伦/费玉清");
  CHECK(info.author == "周杰伦/费玉清");
  CHECK(info.album == "十一月的萧邦");
  CHECK(info.track == "2/10");
  CHECK(info.year == "2005");
}

TEST_CASE("ID3v2.2 frames and ID3v1 fallback") {
  TempDirectory temp;
  std::string frames;
  frames += Id3FrameV22("TT2", std::string(1, '\x00') + "Old Title");
  frames += Id3FrameV22("TP1", std::string(1, '\x00') + "Old Artist");
  frames += Id3FrameV22("TAL", std::string(1, '\x00') + "Old Album");
  frames += Id3FrameV22("TRK", std::string(1, '\x00') + "7");
  frames += Id3FrameV22("TYE", std::string(1, '\x00') + "1999");
  const auto v22 = WriteBytes(temp.path, "song-v22.mp3", Id3Tag(2, frames));
  MetadataInfo info;
  REQUIRE(ReadMetadata(v22, info));
  CHECK(info.title == "Old Title");
  CHECK(info.artist == "Old Artist");
  CHECK(info.album == "Old Album");
  CHECK(info.track == "7");
  CHECK(info.year == "1999");

  std::string v1(128, '\0');
  std::memcpy(v1.data(), "TAG", 3);
  std::memcpy(v1.data() + 3, "V1 Title", 8);
  std::memcpy(v1.data() + 33, "V1 Artist", 9);
  std::memcpy(v1.data() + 63, "V1 Album", 8);
  std::memcpy(v1.data() + 93, "1988", 4);
  v1[125] = '\0';
  v1[126] = static_cast<char>(5);
  const auto v1Path =
      WriteBytes(temp.path, "song-v1.mp3", std::string(1000, '\0') + v1);
  MetadataInfo v1Info;
  REQUIRE(ReadMetadata(v1Path, v1Info));
  CHECK(v1Info.title == "V1 Title");
  CHECK(v1Info.artist == "V1 Artist");
  CHECK(v1Info.author == "V1 Artist");
  CHECK(v1Info.album == "V1 Album");
  CHECK(v1Info.year == "1988");
  CHECK(v1Info.track == "5");
}

TEST_CASE("ID3 unsynchronisation and malformed audio fail safely") {
  TempDirectory temp;
  // ID3v2.3 header unsynchronisation: the stored payload contains 0xFF 0x00,
  // which must decode back to a single 0xFF byte.
  std::string unsyncedBody = "TIT2";
  AppendU32BE(unsyncedBody, 3);  // original (de-unsynchronised) payload size
  AppendU16BE(unsyncedBody, 0);
  unsyncedBody += std::string(1, '\0') + "A\xFF\x00";
  const auto unsync =
      WriteBytes(temp.path, "unsync.mp3", Id3Tag(3, unsyncedBody, 0x80));
  MetadataInfo info;
  REQUIRE(ReadMetadata(unsync, info));
  CHECK(info.title == "A\xC3\xBF");

  // Header claims more bytes than the file contains.
  std::string truncated = "ID3";
  truncated.push_back(static_cast<char>(3));
  truncated.push_back('\0');
  truncated.push_back('\0');
  truncated += SyncSafe32(4096);
  truncated += "TIT2";
  truncated.append(10, '\0');
  const auto truncatedPath =
      WriteBytes(temp.path, "truncated.mp3", truncated);
  MetadataInfo truncatedInfo;
  truncatedInfo.title = "sentinel";
  REQUIRE(ReadMetadata(truncatedPath, truncatedInfo));
  CHECK(truncatedInfo.title.empty());

  // Garbage payload with a valid ID3v2.4 header.
  std::string garbage = "ID3";
  garbage.push_back(static_cast<char>(4));
  garbage.push_back('\0');
  garbage.push_back('\0');
  garbage += SyncSafe32(32);
  garbage.append(32, '\xCC');
  const auto garbagePath = WriteBytes(temp.path, "garbage.mp3", garbage);
  MetadataInfo garbageInfo;
  REQUIRE(ReadMetadata(garbagePath, garbageInfo));
  CHECK(garbageInfo.title.empty());
  CHECK(garbageInfo.artist.empty());
  CHECK(garbageInfo.album.empty());
  CHECK(garbageInfo.year.empty());
}

TEST_CASE("MP4/M4V/MOV video technical tags") {
  TempDirectory temp;
  const auto mp4 = WriteBytes(
      temp.path, "clip.mp4", MakeMp4("avc1", 1920, 1080, 12500, 30, true));
  MetadataInfo info;
  REQUIRE(ReadMetadata(mp4, info));
  CHECK(info.width == 1920);
  CHECK(info.height == 1080);
  CHECK(info.duration == doctest::Approx(12.5).epsilon(1e-6));
  CHECK(info.codec == "avc1");
  CHECK(info.frame_rate == doctest::Approx(30.0).epsilon(1e-6));

  const auto mov = WriteBytes(
      temp.path, "clip.mov", MakeMp4("hvc1", 1280, 720, 5000, 25, false));
  MetadataInfo movInfo;
  REQUIRE(ReadMetadata(mov, movInfo));
  CHECK(movInfo.width == 1280);
  CHECK(movInfo.height == 720);
  CHECK(movInfo.duration == doctest::Approx(5.0).epsilon(1e-6));
  CHECK(movInfo.codec == "hevc");
  CHECK(movInfo.frame_rate == doctest::Approx(25.0).epsilon(1e-6));

  const auto m4v = WriteBytes(
      temp.path, "clip.m4v", MakeMp4("av01", 640, 360, 2000, 24, false));
  MetadataInfo m4vInfo;
  REQUIRE(ReadMetadata(m4v, m4vInfo));
  CHECK(m4vInfo.width == 640);
  CHECK(m4vInfo.height == 360);
  CHECK(m4vInfo.duration == doctest::Approx(2.0).epsilon(1e-6));
  CHECK(m4vInfo.codec == "av01");
  CHECK(m4vInfo.frame_rate == doctest::Approx(24.0).epsilon(1e-6));

  // Audio-only MP4 (.m4a) is best effort: codec and duration only.
  const auto m4a =
      WriteBytes(temp.path, "audio.m4a", MakeAudioMp4(3000));
  MetadataInfo m4aInfo;
  REQUIRE(ReadMetadata(m4a, m4aInfo));
  CHECK(m4aInfo.codec == "aac");
  CHECK(m4aInfo.duration == doctest::Approx(3.0).epsilon(1e-6));
  CHECK(m4aInfo.width == 0);
  CHECK(m4aInfo.height == 0);
  CHECK(m4aInfo.frame_rate == 0.0);
}

TEST_CASE("Matroska/WebM video technical tags") {
  TempDirectory temp;
  const auto mkv = WriteBytes(
      temp.path, "clip.mkv",
      MakeMkv(1280, 720, 12.5, 33333333, "V_MPEG4/ISO/AVC", false));
  MetadataInfo info;
  REQUIRE(ReadMetadata(mkv, info));
  CHECK(info.width == 1280);
  CHECK(info.height == 720);
  CHECK(info.duration == doctest::Approx(12.5).epsilon(1e-6));
  CHECK(info.codec == "avc1");
  CHECK(info.frame_rate == doctest::Approx(30.0).epsilon(1e-3));

  // Cluster before Tracks verifies that unknown top-level elements are skipped.
  const auto hevc = WriteBytes(
      temp.path, "hevc.mkv",
      MakeMkv(1920, 1080, 5.0, 40000000, "V_MPEGH/ISO/HEVC", true));
  MetadataInfo hevcInfo;
  REQUIRE(ReadMetadata(hevc, hevcInfo));
  CHECK(hevcInfo.width == 1920);
  CHECK(hevcInfo.height == 1080);
  CHECK(hevcInfo.duration == doctest::Approx(5.0).epsilon(1e-6));
  CHECK(hevcInfo.codec == "hevc");
  CHECK(hevcInfo.frame_rate == doctest::Approx(25.0).epsilon(1e-3));

  const auto webm = WriteBytes(
      temp.path, "clip.webm", MakeMkv(640, 360, 2.0, 0, "V_VP9", false));
  MetadataInfo webmInfo;
  REQUIRE(ReadMetadata(webm, webmInfo));
  CHECK(webmInfo.width == 640);
  CHECK(webmInfo.height == 360);
  CHECK(webmInfo.duration == doctest::Approx(2.0).epsilon(1e-6));
  CHECK(webmInfo.codec == "vp09");
  CHECK(webmInfo.frame_rate == 0.0);
}

TEST_CASE("font internal names: TTF, OTF, TTC and MacRoman fallback") {
  TempDirectory temp;
  const std::vector<FontNameRecord> records = {
      {3, 1, 0x0409, 1, Utf16Be(u"Test Family")},
      {3, 1, 0x0409, 2, Utf16Be(u"Regular")},
      {3, 1, 0x0409, 4, Utf16Be(u"Test Family Regular")},
      {3, 1, 0x0804, 1, Utf16Be(u"测试字体")},
      {1, 0, 0, 1, "Mac Family"},
  };
  const std::string sfnt = BuildSfnt(BuildNameTable(records));
  const auto ttf = WriteBytes(temp.path, "TestFamily.ttf", sfnt);
  MetadataInfo info;
  REQUIRE(ReadMetadata(ttf, info));
  CHECK(info.font_family == "Test Family");
  CHECK(info.font_subfamily == "Regular");
  CHECK(info.font_full_name == "Test Family Regular");

  const auto otf = WriteBytes(temp.path, "TestFamily.otf", sfnt);
  MetadataInfo otfInfo;
  REQUIRE(ReadMetadata(otf, otfInfo));
  CHECK(otfInfo.font_family == "Test Family");

  const auto ttc = WriteBytes(temp.path, "TestFamily.ttc",
                              BuildTtc(BuildNameTable(records)));
  MetadataInfo ttcInfo;
  REQUIRE(ReadMetadata(ttc, ttcInfo));
  CHECK(ttcInfo.font_family == "Test Family");
  CHECK(ttcInfo.font_full_name == "Test Family Regular");

  const std::vector<FontNameRecord> macRecords = {
      {1, 0, 0, 1, "Caf\x8E"},
      {1, 0, 0, 2, "Regular"},
      {1, 0, 0, 4, "Caf\x8E Regular"},
  };
  const auto mac = WriteBytes(temp.path, "MacOnly.ttf",
                              BuildSfnt(BuildNameTable(macRecords)));
  MetadataInfo macInfo;
  REQUIRE(ReadMetadata(mac, macInfo));
  CHECK(macInfo.font_family == "Café");
  CHECK(macInfo.font_subfamily == "Regular");
  CHECK(macInfo.font_full_name == "Café Regular");
}

TEST_CASE("EXIF GPS and fallback tags from JPEG, TIFF and PNG") {
  TempDirectory temp;
  const std::uint32_t northLat[3][2] = {{39, 1}, {54, 1}, {264, 10}};
  const std::uint32_t eastLon[3][2] = {{116, 1}, {24, 1}, {264, 10}};
  const std::string tiff = MakeExifTiff("N", "E", northLat, eastLon);
  REQUIRE_FALSE(tiff.empty());

  const auto jpg = WriteBytes(temp.path, "north.jpg", WrapJpegExif(tiff));
  MetadataInfo info;
  REQUIRE(ReadMetadata(jpg, info));
  CHECK(info.has_gps);
  CHECK(info.gps_latitude == doctest::Approx(39.9073333333).epsilon(1e-6));
  CHECK(info.gps_longitude == doctest::Approx(116.4073333333).epsilon(1e-6));
  CHECK(info.gps == "39.907333,116.407333");
  CHECK(info.make == "TestCam");
  CHECK(info.model == "Model X");
  CHECK(info.taken == "20240501102030");
  CHECK(info.width == 4032);
  CHECK(info.height == 3024);

  const std::uint32_t southLat[3][2] = {{33, 1}, {52, 1}, {768, 100}};
  const std::uint32_t westLon[3][2] = {{151, 1}, {12, 1}, {3348, 100}};
  const std::string southTiff =
      MakeExifTiff("S", "W", southLat, westLon, "Cam", "M2",
                   "2020:01:02 03:04:05", 100, 200);
  const auto south =
      WriteBytes(temp.path, "south.jpg", WrapJpegExif(southTiff));
  MetadataInfo southInfo;
  REQUIRE(ReadMetadata(south, southInfo));
  CHECK(southInfo.has_gps);
  CHECK(southInfo.gps_latitude == doctest::Approx(-33.8688).epsilon(1e-6));
  CHECK(southInfo.gps_longitude == doctest::Approx(-151.2093).epsilon(1e-6));
  CHECK(southInfo.gps == "-33.868800,-151.209300");

  // Big-endian ("MM") TIFF EXIF is used by many camera vendors.
  const std::string bigEndianTiff =
      MakeExifTiff("S", "W", southLat, westLon, "BigCam", "BE1",
                   "2024:05:01 10:20:30", 800, 600, false);
  const auto bigEndianJpg =
      WriteBytes(temp.path, "big-endian.jpg", WrapJpegExif(bigEndianTiff));
  MetadataInfo bigEndianInfo;
  REQUIRE(ReadMetadata(bigEndianJpg, bigEndianInfo));
  CHECK(bigEndianInfo.has_gps);
  CHECK(bigEndianInfo.gps_latitude ==
        doctest::Approx(-33.8688).epsilon(1e-6));
  CHECK(bigEndianInfo.gps_longitude ==
        doctest::Approx(-151.2093).epsilon(1e-6));
  CHECK(bigEndianInfo.gps == "-33.868800,-151.209300");
  CHECK(bigEndianInfo.make == "BigCam");
  CHECK(bigEndianInfo.model == "BE1");
  CHECK(bigEndianInfo.width == 800);
  CHECK(bigEndianInfo.height == 600);

  const auto tif = WriteBytes(temp.path, "north.tif", tiff);
  MetadataInfo tifInfo;
  REQUIRE(ReadMetadata(tif, tifInfo));
  CHECK(tifInfo.has_gps);
  CHECK(tifInfo.gps_latitude == doctest::Approx(39.9073333333).epsilon(1e-6));
  CHECK(tifInfo.gps_longitude == doctest::Approx(116.4073333333).epsilon(1e-6));

  const auto png =
      WriteBytes(temp.path, "north.png", WrapPngExif(tiff));
  MetadataInfo pngInfo;
  REQUIRE(ReadMetadata(png, pngInfo));
  CHECK(pngInfo.has_gps);
  CHECK(pngInfo.gps_latitude == doctest::Approx(39.9073333333).epsilon(1e-6));
  CHECK(pngInfo.gps_longitude == doctest::Approx(116.4073333333).epsilon(1e-6));
}

TEST_CASE("invalid EXIF GPS and malformed images fail safely") {
  TempDirectory temp;
  const std::uint32_t zeroDenominatorLat[3][2] = {{39, 1}, {54, 1}, {264, 0}};
  const std::uint32_t eastLon[3][2] = {{116, 1}, {24, 1}, {264, 10}};
  const std::string badTiff =
      MakeExifTiff("N", "E", zeroDenominatorLat, eastLon);
  const auto badGps =
      WriteBytes(temp.path, "bad-gps.jpg", WrapJpegExif(badTiff));
  MetadataInfo info;
  REQUIRE(ReadMetadata(badGps, info));
  CHECK_FALSE(info.has_gps);
  CHECK(info.gps.empty());

  const auto garbage =
      WriteBytes(temp.path, "garbage.jpg", std::string(512, '\x5A'));
  MetadataInfo garbageInfo;
  REQUIRE(ReadMetadata(garbage, garbageInfo));
  CHECK_FALSE(garbageInfo.has_gps);
  CHECK(garbageInfo.title.empty());

  const auto noExif = WriteBytes(temp.path, "plain.jpg",
                                 std::string("\xFF\xD8\xFF\xD9", 4));
  MetadataInfo plainInfo;
  REQUIRE(ReadMetadata(noExif, plainInfo));
  CHECK_FALSE(plainInfo.has_gps);
  CHECK(plainInfo.make.empty());
}

TEST_CASE("metadata failures are safe for unsupported and corrupted files") {
  TempDirectory temp;
  const auto garbage =
      WriteBytes(temp.path, "garbage.bin", std::string(1024, '\x7F'));
  MetadataInfo info;
  REQUIRE(ReadMetadata(garbage, info));
  CHECK(info.title.empty());
  CHECK(info.artist.empty());
  CHECK(info.album.empty());
  CHECK(info.codec.empty());
  CHECK(info.font_family.empty());
  CHECK_FALSE(info.has_gps);

  const auto corruptMp4 =
      WriteBytes(temp.path, "corrupt.mp4", "not an mp4 file at all");
  MetadataInfo mp4Info;
  REQUIRE(ReadMetadata(corruptMp4, mp4Info));
  CHECK(mp4Info.width == 0);
  CHECK(mp4Info.height == 0);
  CHECK(mp4Info.duration == 0.0);
  CHECK(mp4Info.codec.empty());

  const auto corruptMkv =
      WriteBytes(temp.path, "corrupt.mkv", std::string(64, '\x11'));
  MetadataInfo mkvInfo;
  REQUIRE(ReadMetadata(corruptMkv, mkvInfo));
  CHECK(mkvInfo.width == 0);
  CHECK(mkvInfo.codec.empty());

  const auto corruptFont =
      WriteBytes(temp.path, "corrupt.ttf", std::string(64, '\x22'));
  MetadataInfo fontInfo;
  REQUIRE(ReadMetadata(corruptFont, fontInfo));
  CHECK(fontInfo.font_family.empty());
  CHECK(fontInfo.font_subfamily.empty());
  CHECK(fontInfo.font_full_name.empty());

  const std::string fullMp4 = MakeMp4("avc1", 1920, 1080, 12500, 30, true);
  const auto truncatedMp4 =
      WriteBytes(temp.path, "truncated.mp4", fullMp4.substr(0, 80));
  MetadataInfo truncatedMp4Info;
  REQUIRE(ReadMetadata(truncatedMp4, truncatedMp4Info));
  CHECK(truncatedMp4Info.width == 0);
  CHECK(truncatedMp4Info.codec.empty());

  const auto empty = WriteBytes(temp.path, "empty.mp3", "");
  MetadataInfo emptyInfo;
  REQUIRE(ReadMetadata(empty, emptyInfo));
  CHECK(emptyInfo.title.empty());

  MetadataInfo missingInfo;
  CHECK_FALSE(ReadMetadata(temp.path / "does-not-exist.mp3", missingInfo));
  CHECK(missingInfo.title.empty());
}

TEST_CASE("system font names are readable when available") {
  const std::filesystem::path arial = L"C:\\Windows\\Fonts\\arial.ttf";
  if (!std::filesystem::exists(arial)) {
    return;
  }
  MetadataInfo info;
  REQUIRE(ReadMetadata(arial, info));
  CHECK(info.font_family == "Arial");
  CHECK(info.font_subfamily == "Regular");
  CHECK(info.font_full_name == "Arial");
}

TEST_CASE("XMP in JPEG APP1: descriptive tags, dates and GPS reverse lookup") {
  TempDirectory temp;
  const std::string body =
      "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">XMP 标题 &amp; "
      "测试</rdf:li></rdf:Alt></dc:title>"
      "<dc:creator><rdf:Seq><rdf:li>Alice Zhang</rdf:li></rdf:Seq>"
      "</dc:creator>"
      "<dc:description><rdf:Alt><rdf:li xml:lang=\"x-default\">XMP "
      "description &lt;demo&gt;</rdf:li></rdf:Alt></dc:description>"
      "<dc:subject><rdf:Bag><rdf:li>alpha</rdf:li><rdf:li>beta</rdf:li>"
      "</rdf:Bag></dc:subject>"
      "<dc:rights><rdf:Alt><rdf:li xml:lang=\"x-default\">\xC2\xA9 2024 "
      "Example</rdf:li></rdf:Alt></dc:rights>";
  const std::string attrs =
      "xmp:CreateDate=\"2024-05-01T10:20:30+08:00\" "
      "xmp:ModifyDate=\"2024-05-02T11:21:31+08:00\" "
      "photoshop:DateCreated=\"2024-04-30T09:08:07+08:00\" "
      "tiff:Make=\"XMPCam\" tiff:Model=\"XMP Model 1\" "
      "exif:GPSLatitude=\"39,54.44N\" exif:GPSLongitude=\"116,24.44E\"";
  const std::string packet = XmpPacket(attrs, body);
  const auto path = WriteBytes(temp.path, "xmp.jpg", WrapJpegXmp(packet));
  MetadataInfo info;
  REQUIRE(ReadMetadata(path, info));
  CHECK(info.title == "XMP 标题 & 测试");
  CHECK(info.author == "Alice Zhang");
  CHECK(info.description == "XMP description <demo>");
  CHECK(info.subject == "XMP description <demo>");
  CHECK(info.keywords == "alpha; beta");
  CHECK(info.copyright == "\xC2\xA9 2024 Example");
  CHECK(info.created == "20240501102030");
  CHECK(info.modified == "20240502112131");
  CHECK(info.taken == "20240430090807");
  CHECK(info.make == "XMPCam");
  CHECK(info.model == "XMP Model 1");
  CHECK(info.has_gps);
  CHECK(info.gps_latitude == doctest::Approx(39.9073333333).epsilon(1e-6));
  CHECK(info.gps_longitude == doctest::Approx(116.4073333333).epsilon(1e-6));
  CHECK(info.gps == "39.907333,116.407333");
  CHECK(info.gps_city == "Beijing");
  CHECK(info.gps_region == "Beijing");
  CHECK(info.gps_country == "China");
}

TEST_CASE("XMP attribute forms, numeric entities and truncated packets") {
  TempDirectory temp;
  // Attribute-only rdf:Description; Headline is used as title fallback.
  const std::string attrs =
      "photoshop:Headline=\"Attr Headline\" dc:creator=\"Bob\" "
      "dc:subject=\"one; two\" xmp:CreateDate=\"2024-01-02T03:04:05Z\" "
      "tiff:Make=\"M\" exif:GPSLatitude=\"39.5N\" "
      "exif:GPSLongitude=\"116.0E\"";
  const auto attrPath = WriteBytes(temp.path, "xmp-attr.jpg",
                                   WrapJpegXmp(XmpPacket(attrs, "")));
  MetadataInfo attrInfo;
  REQUIRE(ReadMetadata(attrPath, attrInfo));
  CHECK(attrInfo.title == "Attr Headline");
  CHECK(attrInfo.author == "Bob");
  CHECK(attrInfo.keywords == "one; two");
  CHECK(attrInfo.created == "20240102030405");
  CHECK(attrInfo.make == "M");
  CHECK(attrInfo.has_gps);
  CHECK(attrInfo.gps_latitude == doctest::Approx(39.5).epsilon(1e-6));
  CHECK(attrInfo.gps_longitude == doctest::Approx(116.0).epsilon(1e-6));
  CHECK(attrInfo.gps_city == "Beijing");
  CHECK(attrInfo.gps_country == "China");

  // Numeric character references.
  const std::string entityBody =
      "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">&#x4E2D;&#25991; "
      "&#38; ok</rdf:li></rdf:Alt></dc:title>";
  const auto entityPath = WriteBytes(
      temp.path, "xmp-entity.jpg", WrapJpegXmp(XmpPacket("", entityBody)));
  MetadataInfo entityInfo;
  REQUIRE(ReadMetadata(entityPath, entityInfo));
  CHECK(entityInfo.title == "中文 & ok");

  // Truncated packet: no closing tags, so nothing should be applied.
  const std::string truncated =
      "<x:xmpmeta><rdf:RDF><rdf:Description><dc:title><rdf:Alt><rdf:li>"
      "Broken";
  const auto truncatedPath =
      WriteBytes(temp.path, "xmp-truncated.jpg", WrapJpegXmp(truncated));
  MetadataInfo truncatedInfo;
  truncatedInfo.title = "sentinel";
  REQUIRE(ReadMetadata(truncatedPath, truncatedInfo));
  CHECK(truncatedInfo.title.empty());
  CHECK(truncatedInfo.description.empty());

  // Unterminated attribute quote: parsing stops safely.
  const std::string badAttr =
      "<rdf:Description xmp:CreateDate=\"2024-01-02T03:04:05Z>"
      "<dc:title>Bad</dc:title></rdf:Description>";
  const auto badAttrPath =
      WriteBytes(temp.path, "xmp-bad-attr.jpg", WrapJpegXmp(badAttr));
  MetadataInfo badAttrInfo;
  REQUIRE(ReadMetadata(badAttrPath, badAttrInfo));
  CHECK(badAttrInfo.title.empty());
  CHECK(badAttrInfo.make.empty());
}

TEST_CASE("PNG iTXt/tEXt text and XMP metadata") {
  TempDirectory temp;
  const std::string pngText = MakePng({
      {"iTXt", PngItxtPayload("Title", "PNG Title")},
      {"iTXt", PngItxtPayload("Author", "PNG Author")},
      {"iTXt", PngItxtPayload("Description", "PNG Description")},
      {"tEXt", PngTextPayload("Copyright", "PNG (c)")},
      {"iTXt", PngItxtPayload("Keywords", "red; green; blue")},
      {"iTXt", PngItxtPayload("Creation Time", "2024-06-07T08:09:10")},
      {"iTXt", PngItxtPayload("Software", "RenameHubTest")},
  });
  const auto textPath = WriteBytes(temp.path, "text.png", pngText);
  MetadataInfo textInfo;
  REQUIRE(ReadMetadata(textPath, textInfo));
  CHECK(textInfo.title == "PNG Title");
  CHECK(textInfo.author == "PNG Author");
  CHECK(textInfo.description == "PNG Description");
  CHECK(textInfo.subject == "PNG Description");
  CHECK(textInfo.copyright == "PNG (c)");
  CHECK(textInfo.keywords == "red; green; blue");
  CHECK(textInfo.created == "20240607080910");

  // XMP inside iTXt with Sydney GPS coordinates.
  const std::string body =
      "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">PNG XMP "
      "Title</rdf:li></rdf:Alt></dc:title>"
      "<dc:creator><rdf:Seq><rdf:li>Carol</rdf:li></rdf:Seq></dc:creator>"
      "<dc:subject><rdf:Bag><rdf:li>x</rdf:li><rdf:li>y</rdf:li></rdf:Bag>"
      "</dc:subject>";
  const std::string attrs =
      "exif:GPSLatitude=\"-33,52.128S\" "
      "exif:GPSLongitude=\"151,12.558E\"";
  const std::string xmp = XmpPacket(attrs, body);
  const std::string pngXmp = MakePng({
      {"iTXt", PngItxtPayload("XML:com.adobe.xmp", xmp)},
  });
  const auto xmpPath = WriteBytes(temp.path, "xmp.png", pngXmp);
  MetadataInfo xmpInfo;
  REQUIRE(ReadMetadata(xmpPath, xmpInfo));
  CHECK(xmpInfo.title == "PNG XMP Title");
  CHECK(xmpInfo.author == "Carol");
  CHECK(xmpInfo.keywords == "x; y");
  CHECK(xmpInfo.has_gps);
  CHECK(xmpInfo.gps_latitude == doctest::Approx(-33.8688).epsilon(1e-6));
  CHECK(xmpInfo.gps_longitude == doctest::Approx(151.2093).epsilon(1e-6));
  CHECK(xmpInfo.gps_city == "Sydney");
  CHECK(xmpInfo.gps_region == "New South Wales");
  CHECK(xmpInfo.gps_country == "Australia");
}

TEST_CASE("WebP XMP chunk metadata and Tokyo reverse lookup") {
  TempDirectory temp;
  const std::string body =
      "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">WebP "
      "Title</rdf:li></rdf:Alt></dc:title>"
      "<dc:creator><rdf:Seq><rdf:li>Dave</rdf:li></rdf:Seq></dc:creator>"
      "<dc:description><rdf:Alt><rdf:li xml:lang=\"x-default\">WebP "
      "Desc</rdf:li></rdf:Alt></dc:description>"
      "<dc:subject><rdf:Bag><rdf:li>w1</rdf:li><rdf:li>w2</rdf:li></rdf:Bag>"
      "</dc:subject>"
      "<dc:rights><rdf:Alt><rdf:li xml:lang=\"x-default\">WebP (c)</rdf:li>"
      "</rdf:Alt></dc:rights>";
  const std::string attrs =
      "xmp:CreateDate=\"2023-12-31T23:59:58Z\" "
      "exif:GPSLatitude=\"35,41.772N\" "
      "exif:GPSLongitude=\"139,41.178E\"";
  const auto path = WriteBytes(temp.path, "meta.webp",
                               WrapWebpXmp(XmpPacket(attrs, body)));
  MetadataInfo info;
  REQUIRE(ReadMetadata(path, info));
  CHECK(info.title == "WebP Title");
  CHECK(info.author == "Dave");
  CHECK(info.description == "WebP Desc");
  CHECK(info.subject == "WebP Desc");
  CHECK(info.keywords == "w1; w2");
  CHECK(info.copyright == "WebP (c)");
  CHECK(info.created == "20231231235958");
  CHECK(info.has_gps);
  CHECK(info.gps_latitude == doctest::Approx(35.6962).epsilon(1e-4));
  CHECK(info.gps_longitude == doctest::Approx(139.6863).epsilon(1e-4));
  CHECK(info.gps_city == "Tokyo");
  CHECK(info.gps_region == "Tokyo");
  CHECK(info.gps_country == "Japan");
}

TEST_CASE("JPEG IPTC-IIM metadata in APP13 Photoshop IRB") {
  TempDirectory temp;
  std::string iptc;
  iptc += IptcDataset(1, 90, "\x1B%G");
  iptc += IptcDataset(2, 5, "IPTC 标题");
  iptc += IptcDataset(2, 80, "IPTC Author");
  iptc += IptcDataset(2, 120, "IPTC caption", true);
  iptc += IptcDataset(2, 25, "alpha");
  iptc += IptcDataset(2, 25, "beta");
  iptc += IptcDataset(2, 116, "IPTC (c)");
  iptc += IptcDataset(2, 55, "20240501");
  iptc += IptcDataset(2, 60, "102030+0800");
  const auto path = WriteBytes(temp.path, "iptc.jpg", WrapJpegIptc(iptc));
  MetadataInfo info;
  REQUIRE(ReadMetadata(path, info));
  CHECK(info.title == "IPTC 标题");
  CHECK(info.author == "IPTC Author");
  CHECK(info.description == "IPTC caption");
  CHECK(info.subject == "IPTC caption");
  CHECK(info.keywords == "alpha; beta");
  CHECK(info.copyright == "IPTC (c)");
  CHECK(info.created == "20240501102030");

  // Headline is used as a title fallback when ObjectName is absent.
  std::string headlineIptc;
  headlineIptc += IptcDataset(2, 105, "IPTC Headline");
  const auto headlinePath =
      WriteBytes(temp.path, "iptc-headline.jpg", WrapJpegIptc(headlineIptc));
  MetadataInfo headlineInfo;
  REQUIRE(ReadMetadata(headlinePath, headlineInfo));
  CHECK(headlineInfo.title == "IPTC Headline");
  CHECK(headlineInfo.description.empty());
}

TEST_CASE("TIFF XMP and IPTC tags") {
  TempDirectory temp;
  const std::string body =
      "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">TIFF XMP "
      "Title</rdf:li></rdf:Alt></dc:title>"
      "<dc:subject><rdf:Bag><rdf:li>t1</rdf:li><rdf:li>t2</rdf:li></rdf:Bag>"
      "</dc:subject>";
  const std::string xmp = XmpPacket("", body);
  std::string iptc;
  iptc += IptcDataset(2, 80, "TIFF Author");
  iptc += IptcDataset(2, 116, "TIFF (c)");
  const auto path =
      WriteBytes(temp.path, "meta.tif", MakeTiffWithXmpIptc(xmp, iptc));
  MetadataInfo info;
  REQUIRE(ReadMetadata(path, info));
  CHECK(info.title == "TIFF XMP Title");
  CHECK(info.author == "TIFF Author");
  CHECK(info.keywords == "t1; t2");
  CHECK(info.copyright == "TIFF (c)");
}

TEST_CASE("FLAC Vorbis comments and stream duration") {
  TempDirectory temp;
  const std::vector<std::pair<std::string, std::string>> comments = {
      {"TITLE", "FLAC 标题"},
      {"ARTIST", "Artist One"},
      {"ARTIST", "Artist Two"},
      {"ALBUM", "FLAC Album"},
      {"TRACKNUMBER", "3/12"},
      {"DATE", "2024-05-01"},
      {"COPYRIGHT", "(c) 2024 FLAC"},
      {"COMMENT", "FLAC comment"},
  };
  std::string flac = "fLaC";
  flac += FlacBlock(0, false, FlacStreamInfo(44100, 110250));
  flac += FlacBlock(4, true, VorbisCommentBlock("RenameHubTest", comments));
  flac += std::string("\xFF\xF8\x00\x00", 4);  // Fake audio bytes.
  const auto path = WriteBytes(temp.path, "song.flac", flac);
  MetadataInfo info;
  REQUIRE(ReadMetadata(path, info));
  CHECK(info.title == "FLAC 标题");
  CHECK(info.artist == "Artist One/Artist Two");
  CHECK(info.author == "Artist One/Artist Two");
  CHECK(info.album == "FLAC Album");
  CHECK(info.track == "3/12");
  CHECK(info.year == "2024");
  CHECK(info.copyright == "(c) 2024 FLAC");
  CHECK(info.description == "FLAC comment");
  CHECK(info.duration == doctest::Approx(2.5).epsilon(1e-6));
  CHECK(info.codec == "flac");
}

TEST_CASE("OGG Vorbis and Opus comments and granule duration") {
  TempDirectory temp;
  const std::string longComment(280, 'z');
  const std::vector<std::pair<std::string, std::string>> vorbisComments = {
      {"TITLE", "OGG 标题"},
      {"ARTIST", "Ogg Artist"},
      {"ALBUM", "Ogg Album"},
      {"TRACKNUMBER", "7"},
      {"DATE", "2023-01-02"},
      {"COPYRIGHT", "Ogg (c)"},
      {"COMMENT", longComment},
  };
  std::string ogg;
  ogg += OggPage(0x02, 0, 1, 0, OggVorbisIdent(44100));
  ogg += OggPage(0x00, 0, 1, 1, OggVorbisComment(vorbisComments));
  ogg += OggPage(0x04, 110250, 1, 2, std::string("\x00\x01\x02\x03", 4));
  const auto vorbisPath = WriteBytes(temp.path, "song.ogg", ogg);
  MetadataInfo vorbisInfo;
  REQUIRE(ReadMetadata(vorbisPath, vorbisInfo));
  CHECK(vorbisInfo.title == "OGG 标题");
  CHECK(vorbisInfo.artist == "Ogg Artist");
  CHECK(vorbisInfo.author == "Ogg Artist");
  CHECK(vorbisInfo.album == "Ogg Album");
  CHECK(vorbisInfo.track == "7");
  CHECK(vorbisInfo.year == "2023");
  CHECK(vorbisInfo.copyright == "Ogg (c)");
  CHECK(vorbisInfo.description == longComment);
  CHECK(vorbisInfo.duration == doctest::Approx(2.5).epsilon(1e-6));
  CHECK(vorbisInfo.codec == "vorbis");

  const std::vector<std::pair<std::string, std::string>> opusComments = {
      {"TITLE", "Opus Title"},
      {"ARTIST", "Opus Artist"},
      {"DATE", "2022-02-02"},
  };
  std::string opus;
  opus += OggPage(0x02, 0, 2, 0, OggOpusHead(312));
  opus += OggPage(0x00, 0, 2, 1, OggOpusTags(opusComments));
  opus += OggPage(0x04, 96312, 2, 2, std::string("\x00\x01\x02\x03", 4));
  const auto opusPath = WriteBytes(temp.path, "song.opus", opus);
  MetadataInfo opusInfo;
  REQUIRE(ReadMetadata(opusPath, opusInfo));
  CHECK(opusInfo.title == "Opus Title");
  CHECK(opusInfo.artist == "Opus Artist");
  CHECK(opusInfo.year == "2022");
  CHECK(opusInfo.duration == doctest::Approx(2.0).epsilon(1e-6));
  CHECK(opusInfo.codec == "opus");
}

TEST_CASE("MP3 duration: CBR, ID3v1, ID3v2 offset, Xing and VBRI") {
  TempDirectory temp;
  const std::uint32_t kCbr48k = 0xFFFB9400u;  // MPEG1 L3 128kbps 48kHz stereo
  const std::size_t kFrame48k = 384;
  // 100 CBR frames = 38400 bytes -> 2.4 s.
  const auto cbrPath =
      WriteBytes(temp.path, "cbr.mp3", Mp3Frames(kCbr48k, kFrame48k, 100));
  MetadataInfo cbrInfo;
  REQUIRE(ReadMetadata(cbrPath, cbrInfo));
  CHECK(cbrInfo.duration == doctest::Approx(2.4).epsilon(1e-6));
  CHECK(cbrInfo.codec == "mp3");

  // ID3v1 tag at the end must not be counted as audio.
  const auto id3v1Path = WriteBytes(
      temp.path, "cbr-id3v1.mp3",
      Mp3Frames(kCbr48k, kFrame48k, 100) + Mp3Id3v1("Title", "Artist"));
  MetadataInfo id3v1Info;
  REQUIRE(ReadMetadata(id3v1Path, id3v1Info));
  CHECK(id3v1Info.duration == doctest::Approx(2.4).epsilon(1e-6));
  CHECK(id3v1Info.title == "Title");

  // ID3v2.3 header must be skipped before locating the first frame.
  std::string id3Frames;
  id3Frames += Id3FrameV23("TIT2", std::string(1, '\x03') + "MP3 With Tag");
  const auto taggedPath = WriteBytes(
      temp.path, "tagged.mp3",
      Id3Tag(3, id3Frames) + Mp3Frames(kCbr48k, kFrame48k, 50));
  MetadataInfo taggedInfo;
  REQUIRE(ReadMetadata(taggedPath, taggedInfo));
  CHECK(taggedInfo.title == "MP3 With Tag");
  CHECK(taggedInfo.duration == doctest::Approx(1.2).epsilon(1e-6));
  CHECK(taggedInfo.codec == "mp3");

  // Xing header: 100 frames at 44.1 kHz -> 100 * 1152 / 44100.
  const std::uint32_t kCbr44k = 0xFFFB9000u;  // MPEG1 L3 128kbps 44.1kHz stereo
  const std::size_t kFrame44k = 417;
  std::string xing = Mp3XingFirstFrame(kCbr44k, kFrame44k, 100);
  for (int index = 1; index < 100; ++index) {
    xing += Mp3Frame(kCbr44k, kFrame44k);
  }
  const auto xingPath = WriteBytes(temp.path, "xing.mp3", xing);
  MetadataInfo xingInfo;
  REQUIRE(ReadMetadata(xingPath, xingInfo));
  CHECK(xingInfo.duration ==
        doctest::Approx(100.0 * 1152.0 / 44100.0).epsilon(1e-6));
  CHECK(xingInfo.codec == "mp3");

  // VBRI header: 50 frames at 44.1 kHz.
  std::string vbri = Mp3VbriFirstFrame(kCbr44k, kFrame44k, 50);
  for (int index = 1; index < 50; ++index) {
    vbri += Mp3Frame(kCbr44k, kFrame44k);
  }
  const auto vbriPath = WriteBytes(temp.path, "vbri.mp3", vbri);
  MetadataInfo vbriInfo;
  REQUIRE(ReadMetadata(vbriPath, vbriInfo));
  CHECK(vbriInfo.duration ==
        doctest::Approx(50.0 * 1152.0 / 44100.0).epsilon(1e-6));
  CHECK(vbriInfo.codec == "mp3");
}

TEST_CASE("MP4/MOV metadata: movie dates, iTunes ilst and QuickTime user data") {
  TempDirectory temp;
  const auto mp4 = WriteBytes(
      temp.path, "meta.mp4",
      MakeMp4("avc1", 1920, 1080, 12500, 30, false, kMp4Creation20240501,
              kMp4Modification20240502, Mp4ItunesUdta()));
  MetadataInfo info;
  REQUIRE(ReadMetadata(mp4, info));
  CHECK(info.title == "MP4 Title");
  CHECK(info.artist == "MP4 Artist");
  CHECK(info.author == "MP4 Artist");
  CHECK(info.album == "MP4 Album");
  CHECK(info.year == "2024");
  CHECK(info.description == "MP4 Comment");
  CHECK(info.copyright == "MP4 (c)");
  CHECK(info.track == "3/12");
  CHECK(info.created == "20240501102030");
  CHECK(info.modified == "20240502112131");
  CHECK(info.width == 1920);
  CHECK(info.height == 1080);
  CHECK(info.duration == doctest::Approx(12.5).epsilon(1e-6));
  CHECK(info.codec == "avc1");
  CHECK(info.frame_rate == doctest::Approx(30.0).epsilon(1e-6));

  const auto mov = WriteBytes(
      temp.path, "meta.mov",
      MakeMp4("hvc1", 1280, 720, 5000, 25, true, kMp4Creation20240501, 0,
              Mp4MovUdta()));
  MetadataInfo movInfo;
  REQUIRE(ReadMetadata(mov, movInfo));
  CHECK(movInfo.title == "MOV Title");
  CHECK(movInfo.artist == "MOV Author");
  CHECK(movInfo.author == "MOV Author");
  CHECK(movInfo.album.empty());
  CHECK(movInfo.year == "2019");
  CHECK(movInfo.description == "MOV Comment");
  CHECK(movInfo.copyright == "MOV (c)");
  CHECK(movInfo.created == "20240501102030");
  CHECK(movInfo.width == 1280);
  CHECK(movInfo.height == 720);
  CHECK(movInfo.duration == doctest::Approx(5.0).epsilon(1e-6));
  CHECK(movInfo.codec == "hevc");
  CHECK(movInfo.frame_rate == doctest::Approx(25.0).epsilon(1e-6));
}

TEST_CASE("Matroska tags and DateUTC") {
  TempDirectory temp;
  const std::vector<std::pair<std::string, std::string>> tags = {
      {"ARTIST", "MKV Artist"},
      {"ALBUM", "MKV Album"},
      {"TRACKNUMBER", "5/9"},
      {"DATE_RELEASED", "2021-07-08"},
      {"COPYRIGHT", "MKV (c)"},
      {"COMMENT", "MKV comment"},
  };
  const auto mkv = WriteBytes(
      temp.path, "meta.mkv",
      MakeMkvWithMetadata(1280, 720, 12.5, 33333333, "V_MPEG4/ISO/AVC",
                          "MKV Info Title", true, kMkvDate20240501Ns, tags));
  MetadataInfo info;
  REQUIRE(ReadMetadata(mkv, info));
  CHECK(info.title == "MKV Info Title");
  CHECK(info.artist == "MKV Artist");
  CHECK(info.author == "MKV Artist");
  CHECK(info.album == "MKV Album");
  CHECK(info.track == "5/9");
  CHECK(info.year == "2021");
  CHECK(info.copyright == "MKV (c)");
  CHECK(info.description == "MKV comment");
  CHECK(info.created == "20240501102030");
  CHECK(info.width == 1280);
  CHECK(info.height == 720);
  CHECK(info.duration == doctest::Approx(12.5).epsilon(1e-6));
  CHECK(info.codec == "avc1");
  CHECK(info.frame_rate == doctest::Approx(30.0).epsilon(1e-3));

  // Tags TITLE is used when the Info Title element is absent.
  const auto tagTitle = WriteBytes(
      temp.path, "tag-title.mkv",
      MakeMkvWithMetadata(640, 360, 2.0, 0, "V_VP9", "", false, 0,
                          {{"TITLE", "MKV Tag Title"},
                           {"ARTIST", "Tag Artist"}}));
  MetadataInfo tagTitleInfo;
  REQUIRE(ReadMetadata(tagTitle, tagTitleInfo));
  CHECK(tagTitleInfo.title == "MKV Tag Title");
  CHECK(tagTitleInfo.artist == "Tag Artist");
  CHECK(tagTitleInfo.codec == "vp09");
  CHECK(tagTitleInfo.duration == doctest::Approx(2.0).epsilon(1e-6));
}

TEST_CASE("offline GPS reverse lookup: matches, radius and empty results") {
  TempDirectory temp;
  // Beijing (39.907333, 116.407333) -> Beijing, China.
  const std::uint32_t beijingLat[3][2] = {{39, 1}, {54, 1}, {264, 10}};
  const std::uint32_t beijingLon[3][2] = {{116, 1}, {24, 1}, {264, 10}};
  const std::string beijingTiff =
      MakeExifTiff("N", "E", beijingLat, beijingLon);
  const auto beijing =
      WriteBytes(temp.path, "beijing.jpg", WrapJpegExif(beijingTiff));
  MetadataInfo beijingInfo;
  REQUIRE(ReadMetadata(beijing, beijingInfo));
  CHECK(beijingInfo.has_gps);
  CHECK(beijingInfo.gps_city == "Beijing");
  CHECK(beijingInfo.gps_region == "Beijing");
  CHECK(beijingInfo.gps_country == "China");

  // 39.5N, 116.0E is about 63 km from Beijing and still inside the radius.
  const std::uint32_t nearLat[3][2] = {{39, 1}, {30, 1}, {0, 1}};
  const std::uint32_t nearLon[3][2] = {{116, 1}, {0, 1}, {0, 1}};
  const std::string nearTiff = MakeExifTiff("N", "E", nearLat, nearLon);
  const auto nearBeijing =
      WriteBytes(temp.path, "near-beijing.jpg", WrapJpegExif(nearTiff));
  MetadataInfo nearInfo;
  REQUIRE(ReadMetadata(nearBeijing, nearInfo));
  CHECK(nearInfo.has_gps);
  CHECK(nearInfo.gps_city == "Beijing");
  CHECK(nearInfo.gps_country == "China");

  // Guangzhou: region is Guangdong.
  const std::uint32_t gzLat[3][2] = {{23, 1}, {7, 1}, {4460, 100}};
  const std::uint32_t gzLon[3][2] = {{113, 1}, {15, 1}, {5184, 100}};
  const std::string gzTiff = MakeExifTiff("N", "E", gzLat, gzLon);
  const auto gz =
      WriteBytes(temp.path, "guangzhou.jpg", WrapJpegExif(gzTiff));
  MetadataInfo gzInfo;
  REQUIRE(ReadMetadata(gz, gzInfo));
  CHECK(gzInfo.has_gps);
  CHECK(gzInfo.gps_city == "Guangzhou");
  CHECK(gzInfo.gps_region == "Guangdong");
  CHECK(gzInfo.gps_country == "China");

  // Middle of the Pacific: GPS is kept, lookup fields stay empty.
  const std::uint32_t zeroLat[3][2] = {{0, 1}, {0, 1}, {0, 1}};
  const std::uint32_t oceanLon[3][2] = {{150, 1}, {0, 1}, {0, 1}};
  const std::string oceanTiff = MakeExifTiff("N", "W", zeroLat, oceanLon);
  const auto ocean =
      WriteBytes(temp.path, "ocean.jpg", WrapJpegExif(oceanTiff));
  MetadataInfo oceanInfo;
  REQUIRE(ReadMetadata(ocean, oceanInfo));
  CHECK(oceanInfo.has_gps);
  CHECK(oceanInfo.gps == "0.000000,-150.000000");
  CHECK(oceanInfo.gps_city.empty());
  CHECK(oceanInfo.gps_region.empty());
  CHECK(oceanInfo.gps_country.empty());

  // No GPS -> no lookup fields.
  const auto plain =
      WriteBytes(temp.path, "plain.jpg", std::string("\xFF\xD8\xFF\xD9", 4));
  MetadataInfo plainInfo;
  REQUIRE(ReadMetadata(plain, plainInfo));
  CHECK_FALSE(plainInfo.has_gps);
  CHECK(plainInfo.gps_city.empty());
  CHECK(plainInfo.gps_country.empty());
}

TEST_CASE("advanced metadata parsers fail safely on corrupt or truncated input") {
  TempDirectory temp;
  // Truncated IPTC dataset length inside APP13.
  std::string badIptc;
  badIptc += IptcDataset(2, 5, "IPTC Title");
  badIptc += std::string("\x1C\x02\x78\x01\x00", 5);  // Claims 256 bytes.
  const auto badIptcPath =
      WriteBytes(temp.path, "bad-iptc.jpg", WrapJpegIptc(badIptc));
  MetadataInfo badIptcInfo;
  REQUIRE(ReadMetadata(badIptcPath, badIptcInfo));
  CHECK(badIptcInfo.title == "IPTC Title");
  CHECK(badIptcInfo.description.empty());

  // Compressed iTXt with an invalid zlib payload is skipped safely. Valid
  // zlib-compressed iTXt/zTXt streams are covered by test_metadata_v3.cpp.
  const std::string compressedPng = MakePng({
      {"iTXt", PngItxtPayload("XML:com.adobe.xmp", "not-zlib", true)},
  });
  const auto compressedPath =
      WriteBytes(temp.path, "compressed.png", compressedPng);
  MetadataInfo compressedInfo;
  REQUIRE(ReadMetadata(compressedPath, compressedInfo));
  CHECK(compressedInfo.title.empty());

  // Truncated FLAC comment block: STREAMINFO still yields duration/codec.
  std::string badFlac = "fLaC";
  badFlac += FlacBlock(0, false, FlacStreamInfo(44100, 110250));
  badFlac += std::string("\x84\x00\x00\x40", 4);  // 64 bytes claimed.
  badFlac += "TITLE=Broken";
  const auto badFlacPath = WriteBytes(temp.path, "bad.flac", badFlac);
  MetadataInfo badFlacInfo;
  badFlacInfo.title = "sentinel";
  REQUIRE(ReadMetadata(badFlacPath, badFlacInfo));
  CHECK(badFlacInfo.title.empty());
  CHECK(badFlacInfo.duration == doctest::Approx(2.5).epsilon(1e-6));
  CHECK(badFlacInfo.codec == "flac");

  // Truncated OGG comment page: identification parsed, comment skipped.
  std::string badOgg;
  badOgg += OggPage(0x02, 0, 1, 0, OggVorbisIdent(44100));
  badOgg += OggPage(0x00, 0, 1, 1, OggVorbisComment({{"TITLE", "OGG Title"}}));
  badOgg = badOgg.substr(0, badOgg.size() - 10);
  const auto badOggPath = WriteBytes(temp.path, "bad.ogg", badOgg);
  MetadataInfo badOggInfo;
  REQUIRE(ReadMetadata(badOggPath, badOggInfo));
  CHECK(badOggInfo.codec == "vorbis");
  CHECK(badOggInfo.title.empty());
  CHECK(badOggInfo.duration == 0.0);

  // Garbage and truncated MP3 frames.
  const auto garbageMp3 =
      WriteBytes(temp.path, "garbage.mp3", std::string(2048, '\x55'));
  MetadataInfo garbageMp3Info;
  REQUIRE(ReadMetadata(garbageMp3, garbageMp3Info));
  CHECK(garbageMp3Info.duration == 0.0);
  CHECK(garbageMp3Info.codec.empty());

  const auto shortMp3 = WriteBytes(
      temp.path, "short.mp3", Mp3Frame(0xFFFB9400u, 384).substr(0, 100));
  MetadataInfo shortMp3Info;
  REQUIRE(ReadMetadata(shortMp3, shortMp3Info));
  CHECK(shortMp3Info.duration == 0.0);
  CHECK(shortMp3Info.codec.empty());

  // Malformed iTunes ilst inside an otherwise valid MP4.
  const std::string brokenIlst =
      Mp4Box("ilst", Mp4Box(kMp4TitleType, std::string(3, '\0')));
  const std::string brokenUdta =
      Mp4Box("udta", Mp4FullBox("meta", 0, 0, brokenIlst));
  const auto badMp4 = WriteBytes(
      temp.path, "bad-meta.mp4",
      MakeMp4("avc1", 1920, 1080, 12500, 30, false, kMp4Creation20240501, 0,
              brokenUdta));
  MetadataInfo badMp4Info;
  REQUIRE(ReadMetadata(badMp4, badMp4Info));
  CHECK(badMp4Info.title.empty());
  CHECK(badMp4Info.width == 1920);
  CHECK(badMp4Info.duration == doctest::Approx(12.5).epsilon(1e-6));
  CHECK(badMp4Info.created == "20240501102030");

  // Truncated Matroska Tags: Info/Tracks still parse, tags are ignored.
  std::string badMkv = MakeMkvWithMetadata(
      1280, 720, 5.0, 33333333, "V_MPEG4/ISO/AVC", "MKV Safe Title", false, 0,
      {{"ARTIST", "Should Not Appear"}}, false);
  badMkv = badMkv.substr(0, badMkv.size() - 8);
  const auto badMkvPath = WriteBytes(temp.path, "bad-tags.mkv", badMkv);
  MetadataInfo badMkvInfo;
  REQUIRE(ReadMetadata(badMkvPath, badMkvInfo));
  CHECK(badMkvInfo.title == "MKV Safe Title");
  CHECK(badMkvInfo.artist.empty());
  CHECK(badMkvInfo.width == 1280);
  CHECK(badMkvInfo.duration == doctest::Approx(5.0).epsilon(1e-6));

  // Truncated TIFF: IFD0 cannot be parsed, so no fields are read.
  std::string badTiff = MakeTiffWithXmpIptc("xmp-data", "iptc-data");
  badTiff = badTiff.substr(0, 30);
  const auto badTiffPath = WriteBytes(temp.path, "bad-meta.tif", badTiff);
  MetadataInfo badTiffInfo;
  REQUIRE(ReadMetadata(badTiffPath, badTiffInfo));
  CHECK(badTiffInfo.title.empty());
  CHECK(badTiffInfo.author.empty());

  // Empty files for the new audio containers.
  for (const char* name : {"empty.flac", "empty.ogg", "empty.opus"}) {
    const auto emptyPath = WriteBytes(temp.path, name, "");
    MetadataInfo emptyInfo;
    REQUIRE(ReadMetadata(emptyPath, emptyInfo));
    CHECK(emptyInfo.title.empty());
    CHECK(emptyInfo.duration == 0.0);
  }
}
