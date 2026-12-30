#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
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
                    std::uint32_t fps, bool moovAtEnd) {
  static const std::uint32_t kMatrix[9] = {0x00010000, 0,         0,
                                           0,          0x00010000, 0,
                                           0,          0,          0x40000000};
  std::string mvhdBody;
  AppendU32BE(mvhdBody, 0);  // creation
  AppendU32BE(mvhdBody, 0);  // modification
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
  const std::string moov = Mp4Box("moov", mvhd + trak);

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
