// Round-3 metadata coverage tests (task-31):
//   * META-001: HEIC/HEIF/AVIF ISOBMFF metadata (EXIF items, XMP uuid/mime
//     items, ispe dimensions) and image edge cases (no EXIF, truncated
//     JPEG/TIFF, >64 KiB fields, IPTC charset fallbacks, compressed PNG text,
//     GPS reverse-lookup boundaries).
//   * META-002: encrypted/corrupt/truncated/large-stream PDFs and Info
//     dictionary boundaries (UTF-16BE/LE BOM, PDFDocEncoding, escapes,
//     long strings, incremental trailers, object-stream decoys).
//   * META-003: docx/xlsx/pptx docProps/core.xml + app.xml, missing
//     properties, corrupt/non-OOXML ZIPs and oversized core.xml.
//
// All samples are synthesized in a temporary directory; nothing is downloaded
// and no real user files are touched.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include <algorithm>
#include <array>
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
           ("renamehub-meta-v3-tests-" + GenerateRandomHex(8));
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

void AppendU64BE(std::string& out, std::uint64_t value) {
  for (int index = 7; index >= 0; --index) {
    out.push_back(static_cast<char>((value >> (index * 8)) & 0xFF));
  }
}

void AppendU64LE(std::string& out, std::uint64_t value) {
  for (int index = 0; index < 8; ++index) {
    out.push_back(static_cast<char>((value >> (index * 8)) & 0xFF));
  }
}

int HexDigit(char character) {
  if (character >= '0' && character <= '9') return character - '0';
  if (character >= 'a' && character <= 'f') return character - 'a' + 10;
  if (character >= 'A' && character <= 'F') return character - 'A' + 10;
  return -1;
}

std::string HexDecode(const std::string& hex) {
  std::string out;
  int high = -1;
  for (const char character : hex) {
    const int digit = HexDigit(character);
    if (digit < 0) continue;
    if (high < 0) {
      high = digit;
    } else {
      out.push_back(static_cast<char>((high << 4) | digit));
      high = -1;
    }
  }
  return out;
}

std::uint32_t Crc32(const std::string& data) {
  std::uint32_t crc = 0xFFFFFFFFu;
  for (const char character : data) {
    crc ^= static_cast<unsigned char>(character);
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc & 1u) != 0 ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
    }
  }
  return crc ^ 0xFFFFFFFFu;
}

std::string Utf16Be(const std::u16string& text) {
  std::string out;
  for (const char16_t unit : text) {
    out.push_back(static_cast<char>((unit >> 8) & 0xFF));
    out.push_back(static_cast<char>(unit & 0xFF));
  }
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

std::string Utf16BeHex(const std::u16string& text) {
  static const char kDigits[] = "0123456789ABCDEF";
  std::string out = "FEFF";
  for (const char16_t unit : text) {
    out.push_back(kDigits[(unit >> 12) & 0xF]);
    out.push_back(kDigits[(unit >> 8) & 0xF]);
    out.push_back(kDigits[(unit >> 4) & 0xF]);
    out.push_back(kDigits[unit & 0xF]);
  }
  return out;
}

std::string Utf16LeHex(const std::u16string& text) {
  static const char kDigits[] = "0123456789ABCDEF";
  std::string out = "FFFE";
  for (const char16_t unit : text) {
    const unsigned lowByte = static_cast<unsigned>(unit) & 0xFFu;
    const unsigned highByte = (static_cast<unsigned>(unit) >> 8) & 0xFFu;
    out.push_back(kDigits[(lowByte >> 4) & 0xF]);
    out.push_back(kDigits[lowByte & 0xF]);
    out.push_back(kDigits[(highByte >> 4) & 0xF]);
    out.push_back(kDigits[highByte & 0xF]);
  }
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

// Minimal TIFF/EXIF block with Make/Model/DateTimeOriginal/PixelDimensions and
// optional GPS. Same layout as the round-2 builder so it is known-good.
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
  AppendExifU16(out, 3, littleEndian);
  AppendIfdEntry(out, 0x9003, 2,
                 static_cast<std::uint32_t>(dateTimeOriginal.size() + 1),
                 static_cast<std::uint32_t>(dateOffset), littleEndian);
  AppendIfdEntry(out, 0xA002, 4, 1, width, littleEndian);
  AppendIfdEntry(out, 0xA003, 4, 1, height, littleEndian);
  AppendExifU32(out, 0, littleEndian);
  out += dateTimeOriginal;
  out.push_back('\0');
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

// Little-endian TIFF with a single ASCII tag in IFD0 (used for oversized-field
// and truncation tests).
std::string MakeTiffSingleAscii(std::uint16_t tag, const std::string& value) {
  std::string out;
  out += "II";
  AppendU16LE(out, 42);
  AppendU32LE(out, 8);
  AppendU16LE(out, 1);
  AppendIfdEntry(out, tag, 2, static_cast<std::uint32_t>(value.size() + 1), 26,
                 true);
  AppendU32LE(out, 0);
  out += value;
  out.push_back('\0');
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

std::string IptcDataset(int record, int dataset, const std::string& value) {
  std::string out;
  out.push_back(static_cast<char>(0x1C));
  out.push_back(static_cast<char>(record));
  out.push_back(static_cast<char>(dataset));
  AppendU16BE(out, static_cast<std::uint16_t>(value.size()));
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

// --- PNG builders ----------------------------------------------------------

// Raw DEFLATE stream made of stored blocks (BTYPE=00). Valid input for any
// inflater and easy to synthesize without a compressor.
std::string DeflateRawStore(const std::string& data) {
  std::string out;
  std::size_t position = 0;
  do {
    const std::size_t remaining = data.size() - position;
    const std::size_t chunk = std::min<std::size_t>(remaining, 65535);
    const bool final = position + chunk >= data.size();
    out.push_back(static_cast<char>(final ? 1 : 0));
    AppendU16LE(out, static_cast<std::uint16_t>(chunk));
    AppendU16LE(out, static_cast<std::uint16_t>(~chunk & 0xFFFFu));
    out.append(data, position, chunk);
    position += chunk;
    if (final) {
      break;
    }
  } while (true);
  return out;
}

// zlib-wrapped stored-block stream (CMF/FLG + raw DEFLATE + Adler-32).
std::string ZlibStore(const std::string& data) {
  std::string out;
  out.push_back(static_cast<char>(0x78));
  out.push_back(static_cast<char>(0x01));
  out += DeflateRawStore(data);
  std::uint32_t a = 1;
  std::uint32_t b = 0;
  for (const char character : data) {
    a = (a + static_cast<unsigned char>(character)) % 65521u;
    b = (b + a) % 65521u;
  }
  AppendU32BE(out, (b << 16) | a);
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

std::string PngTextPayload(const std::string& keyword,
                           const std::string& text) {
  std::string out = keyword;
  out.push_back('\0');
  out += text;
  return out;
}

std::string PngZtxtPayload(const std::string& keyword,
                           const std::string& compressed,
                           int method = 0) {
  std::string out = keyword;
  out.push_back('\0');
  out.push_back(static_cast<char>(method));
  out += compressed;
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

// --- OOXML / ZIP builders --------------------------------------------------

struct ZipBuildEntry {
  std::string name;
  std::string data;        // Uncompressed bytes (or size placeholder).
  std::string compressed;  // Raw DEFLATE bytes when method == 8.
  std::uint16_t method = 0;
  std::uint16_t flags = 0;
  bool crcOverride = false;
  std::uint32_t crc = 0;
};

std::string BuildZip(const std::vector<ZipBuildEntry>& entries) {
  std::string out;
  struct Central {
    std::string name;
    std::uint16_t flags = 0;
    std::uint16_t method = 0;
    std::uint32_t crc = 0;
    std::uint32_t compressedSize = 0;
    std::uint32_t uncompressedSize = 0;
    std::uint32_t offset = 0;
  };
  std::vector<Central> centrals;
  for (const ZipBuildEntry& entry : entries) {
    const std::string& payload =
        entry.method == 8 ? entry.compressed : entry.data;
    const std::uint32_t crc =
        entry.crcOverride ? entry.crc : Crc32(entry.data);
    const std::uint32_t uncompressedSize =
        static_cast<std::uint32_t>(entry.data.size());
    const std::uint32_t offset = static_cast<std::uint32_t>(out.size());
    AppendU32LE(out, 0x04034b50u);
    AppendU16LE(out, 20);  // version needed
    AppendU16LE(out, entry.flags);
    AppendU16LE(out, entry.method);
    AppendU16LE(out, 0);  // mod time
    AppendU16LE(out, 0);  // mod date
    AppendU32LE(out, crc);
    AppendU32LE(out, static_cast<std::uint32_t>(payload.size()));
    AppendU32LE(out, uncompressedSize);
    AppendU16LE(out, static_cast<std::uint16_t>(entry.name.size()));
    AppendU16LE(out, 0);  // extra length
    out += entry.name;
    out += payload;
    Central central;
    central.name = entry.name;
    central.flags = entry.flags;
    central.method = entry.method;
    central.crc = crc;
    central.compressedSize = static_cast<std::uint32_t>(payload.size());
    central.uncompressedSize = uncompressedSize;
    central.offset = offset;
    centrals.push_back(std::move(central));
  }
  const std::uint32_t directoryOffset = static_cast<std::uint32_t>(out.size());
  for (const Central& central : centrals) {
    AppendU32LE(out, 0x02014b50u);
    AppendU16LE(out, 20);  // version made by
    AppendU16LE(out, 20);  // version needed
    AppendU16LE(out, central.flags);
    AppendU16LE(out, central.method);
    AppendU16LE(out, 0);
    AppendU16LE(out, 0);
    AppendU32LE(out, central.crc);
    AppendU32LE(out, central.compressedSize);
    AppendU32LE(out, central.uncompressedSize);
    AppendU16LE(out, static_cast<std::uint16_t>(central.name.size()));
    AppendU16LE(out, 0);  // extra
    AppendU16LE(out, 0);  // comment
    AppendU16LE(out, 0);  // disk
    AppendU16LE(out, 0);  // internal attributes
    AppendU32LE(out, 0);  // external attributes
    AppendU32LE(out, central.offset);
    out += central.name;
  }
  const std::uint32_t directorySize =
      static_cast<std::uint32_t>(out.size()) - directoryOffset;
  AppendU32LE(out, 0x06054b50u);
  AppendU16LE(out, 0);
  AppendU16LE(out, 0);
  AppendU16LE(out, static_cast<std::uint16_t>(centrals.size()));
  AppendU16LE(out, static_cast<std::uint16_t>(centrals.size()));
  AppendU32LE(out, directorySize);
  AppendU32LE(out, directoryOffset);
  AppendU16LE(out, 0);
  return out;
}

const char kContentTypesXml[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
    "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/"
    "content-types\"><Default Extension=\"xml\" "
    "ContentType=\"application/xml\"/></Types>";

// These XML samples are byte-identical to the ones compressed with Python
// zlib for the deflated-entry tests (see kCoreDeflatedHex / kAppDeflatedHex).
const std::string kCoreXml =
    "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
    "<cp:coreProperties xmlns:cp=\"http://schemas.openxmlformats.org/package/2006/metadata/core-properties\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" xmlns:dcterms=\"http://purl.org/dc/terms/\" xmlns:dcmitype=\"http://purl.org/dc/dcmitype/\" xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\">\n"
    "  <dc:title>年度报告 &amp; 计划</dc:title>\n"
    "  <dc:subject>财务汇总</dc:subject>\n"
    "  <dc:creator>张三</dc:creator>\n"
    "  <cp:keywords>财务; 年度; 计划</cp:keywords>\n"
    "  <dc:description>2024 年度总结 &lt;草稿&gt;</dc:description>\n"
    "  <cp:lastModifiedBy>李四</cp:lastModifiedBy>\n"
    "  <cp:category>报告</cp:category>\n"
    "  <dcterms:created xsi:type=\"dcterms:W3CDTF\">2024-05-01T10:20:30Z</dcterms:created>\n"
    "  <dcterms:modified xsi:type=\"dcterms:W3CDTF\">2024-05-02T11:21:31Z</dcterms:modified>\n"
    "</cp:coreProperties>\n"
    ;
const std::string kAppXml =
    "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
    "<Properties xmlns=\"http://schemas.openxmlformats.org/officeDocument/2006/extended-properties\" xmlns:vt=\"http://schemas.openxmlformats.org/officeDocument/2006/docPropsVTypes\">\n"
    "  <Application>Microsoft Office Word</Application>\n"
    "  <AppVersion>16.0000</AppVersion>\n"
    "  <Company>RenameHub Test Co.</Company>\n"
    "  <Manager>王五</Manager>\n"
    "  <Pages>12</Pages>\n"
    "  <Words>3456</Words>\n"
    "</Properties>\n"
    ;

const std::string kCoreDeflatedHex = "8D934F6B143118C6EFFB29420E7B9BCD6456456677A7A0D29305C115A5B798BC9D8E9D3F21499DEECD9B76A1827A2C052B289E0A851E5A2BF8659CED7E0CB3D999E9567BF0983CBFF7799FE44D866B7B598A5E83D249918F30EDF91841CE0B91E4F1083F1BAF7BF731D286E582A5450E233C018DD7A2CE90CB90170A9EA84282320968648D721D7239C2DBC6C89010CDB72163BA6789DC8A5B85CA98B14B1513C9F80E8B8104BE7F8F64609860869185A1275B475C5B0ADE5ACA5D953A03C109A490416E34A13D4AAE59032AD3B716386585CC123391702BDA882DBDA793162CCBB257F61D6AF353F262E3F15377542FC91757C501471D8486828726312944D5C559F5E3DB6CFAB5FA30455D96C9019A9F1C57EF3E0E49CBD4057AF7E52BE0269A9F7DA9A6C7B3D3B7B337978E6A849AE30A98295454FDFCFCFB7CDF11CDD682B0D3D981495928A16BAB015AA6B86EBDCAD4AE0234578934F62D44811FDCA96B6C86ABCB4FA89B9AC1FC60FFEAFBAF6E6C06AEE76A41DD3765DA6CD8F7B395807830896647EFABC343D7ED2FA5E639331017CA92EE7E1CD9EE2D73B9C12DCF0702D95184CBC135CAF3FEC347E375EC227BFE5DCFA763EA87811FF6FDCD45CC1BF5373CB33ACEFF9806634AC380867DBA62DA18D81F41FEF91251E70F";
const std::string kAppDeflatedHex = "9D90414EC3301045F73985E57DE3A440842AC7152A426C2A2A14CADA38933452E2B16CB76ACE80C48AD3701E24AE81D334156BBCFA33FFCFD378F8F2D8B5E400D635A8739AC60925A015968DAE73FA523CCC6E29715EEA52B6A821A73D38BA1411DF5834607D038E04827639DD796F168C39B5834EBA38D83A3815DA4EFA50DA9A6155350AEE51ED3BD09ECD93246370F4A04B2867E602A4237171F0FF8596A886FDDCB6E84DE08988107E674CDB28E9C33FC5BA51161D569E3C9DA6C92BDA92B3BF91F3C876BC8C48B33809EF94997A4364859D91BA17CFA065078FFB375280F3648531679337E4D652CB1AACF8F978FFFEFAE46CAA076F139413E99CB3510DBD612127AEAE6F32CE461D05FB722211FD02";
const std::string kFixedAppDeflatedHex = "B30928CA2F482D2AC94C2DB6B3712C28C8C94C4E2CC9CCCFB373CBAC484D010AD8E8238BDAE823A90700";
const std::string kBombDeflatedHex = "EDC1010D000000C2A06CEF5FCA1E0E280000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000F831";

ZipBuildEntry StoredEntry(const std::string& name, const std::string& data,
                          std::uint16_t flags = 0) {
  ZipBuildEntry entry;
  entry.name = name;
  entry.data = data;
  entry.method = 0;
  entry.flags = flags;
  return entry;
}

ZipBuildEntry DeflatedEntry(const std::string& name,
                            const std::string& rawDeflate,
                            std::size_t uncompressedSize, std::uint32_t crc,
                            std::uint16_t flags = 0) {
  ZipBuildEntry entry;
  entry.name = name;
  entry.method = 8;
  entry.flags = flags;
  entry.compressed = rawDeflate;
  entry.data.assign(uncompressedSize, '\0');
  entry.crcOverride = true;
  entry.crc = crc;
  return entry;
}

// Builds a minimal OOXML package. Empty strings omit the corresponding part.
std::string BuildOoxmlPackage(const std::string& coreXml,
                              const std::string& appXml,
                              bool includeContentTypes = true,
                              std::uint16_t flags = 0) {
  std::vector<ZipBuildEntry> entries;
  if (includeContentTypes) {
    entries.push_back(
        StoredEntry("[Content_Types].xml", kContentTypesXml, flags));
  }
  if (!coreXml.empty()) {
    entries.push_back(StoredEntry("docProps/core.xml", coreXml, flags));
  }
  if (!appXml.empty()) {
    entries.push_back(StoredEntry("docProps/app.xml", appXml, flags));
  }
  return BuildZip(entries);
}

// --- HEIF/AVIF (ISOBMFF) builders ------------------------------------------

std::string HeifBox(const std::string& type, const std::string& payload) {
  std::string out;
  AppendU32BE(out, static_cast<std::uint32_t>(payload.size() + 8));
  out += type;
  out += payload;
  return out;
}

std::string HeifFullBox(const std::string& type, int version,
                        std::uint32_t flags, const std::string& body) {
  std::string payload;
  payload.push_back(static_cast<char>(version));
  payload.push_back(static_cast<char>((flags >> 16) & 0xFF));
  payload.push_back(static_cast<char>((flags >> 8) & 0xFF));
  payload.push_back(static_cast<char>(flags & 0xFF));
  payload += body;
  return HeifBox(type, payload);
}

struct HeifItemSpec {
  std::uint32_t id = 0;
  std::string type;
  std::string name;
  std::string contentType;
  std::string data;
};

struct HeifIrefSpec {
  std::string type;
  std::uint32_t from = 0;
  std::vector<std::uint32_t> to;
};

struct HeifSpec {
  std::string majorBrand = "heic";
  std::vector<std::string> compatibleBrands = {"mif1", "heic"};
  std::vector<HeifItemSpec> items;
  std::vector<HeifIrefSpec> irefs;
  std::uint32_t primaryId = 1;
  std::vector<std::pair<std::uint32_t, std::uint32_t>> ispes = {{4032, 3024}};
  std::vector<std::pair<std::uint32_t, std::vector<std::uint32_t>>>
      associations = {{1, {1}}};
  bool includeFtyp = true;
  bool includeMeta = true;
  bool includePitm = true;
  bool includeIinf = true;
  bool includeIloc = true;
  bool includeIref = true;
  bool includeIprp = true;
  bool includeIdat = false;
  bool includeHdlr = true;
  bool includeMdat = true;
  bool includeUuidXmp = false;
  std::string xmpUuid;
  std::uint64_t metaSizeOverride = 0;  // Non-zero forces a bogus meta size.
};

std::string BuildHeif(const HeifSpec& spec) {
  std::string itemData;
  std::vector<std::uint32_t> dataOffsets(spec.items.size(), 0);
  for (std::size_t index = 0; index < spec.items.size(); ++index) {
    if (!spec.items[index].data.empty()) {
      dataOffsets[index] = static_cast<std::uint32_t>(itemData.size());
      itemData += spec.items[index].data;
    }
  }
  const auto buildMeta = [&](std::uint32_t absoluteDataStart) -> std::string {
    std::string children;
    if (spec.includeHdlr) {
      std::string body;
      AppendU32BE(body, 0);
      body += "pict";
      body.append(12, '\0');
      body.push_back('\0');
      children += HeifFullBox("hdlr", 0, 0, body);
    }
    if (spec.includePitm) {
      std::string body;
      AppendU16BE(body, static_cast<std::uint16_t>(spec.primaryId));
      children += HeifFullBox("pitm", 0, 0, body);
    }
    if (spec.includeIinf) {
      std::string entries;
      for (const HeifItemSpec& item : spec.items) {
        std::string infe;
        infe.push_back(2);  // version 2
        infe.push_back(0);
        infe.push_back(0);
        infe.push_back(0);
        AppendU16BE(infe, static_cast<std::uint16_t>(item.id));
        AppendU16BE(infe, 0);  // protection index
        infe += item.type;
        infe += item.name;
        infe.push_back('\0');
        if (item.type == "mime") {
          infe += item.contentType;
          infe.push_back('\0');
        }
        entries += HeifBox("infe", infe);
      }
      std::string body;
      AppendU16BE(body, static_cast<std::uint16_t>(spec.items.size()));
      body += entries;
      children += HeifFullBox("iinf", 0, 0, body);
    }
    if (spec.includeIref && !spec.irefs.empty()) {
      std::string refs;
      for (const HeifIrefSpec& ref : spec.irefs) {
        std::string payload;
        AppendU16BE(payload, static_cast<std::uint16_t>(ref.from));
        AppendU16BE(payload, static_cast<std::uint16_t>(ref.to.size()));
        for (const std::uint32_t target : ref.to) {
          AppendU16BE(payload, static_cast<std::uint16_t>(target));
        }
        refs += HeifBox(ref.type, payload);
      }
      children += HeifFullBox("iref", 0, 0, refs);
    }
    if (spec.includeIloc) {
      const bool useIdat = spec.includeIdat;
      std::string body;
      body.push_back(static_cast<char>(0x44));  // offset 4, length 4
      body.push_back(static_cast<char>(0x00));  // base 0, index 0
      std::vector<std::size_t> dataItems;
      for (std::size_t index = 0; index < spec.items.size(); ++index) {
        if (!spec.items[index].data.empty()) {
          dataItems.push_back(index);
        }
      }
      AppendU16BE(body, static_cast<std::uint16_t>(dataItems.size()));
      for (const std::size_t index : dataItems) {
        const HeifItemSpec& item = spec.items[index];
        AppendU16BE(body, static_cast<std::uint16_t>(item.id));
        if (useIdat) {
          AppendU16BE(body, 1);  // construction_method = idat
        }
        AppendU16BE(body, 0);  // data_reference_index
        AppendU16BE(body, 1);  // extent_count
        const std::uint32_t offset =
            useIdat ? dataOffsets[index]
                    : absoluteDataStart + dataOffsets[index];
        AppendU32BE(body, offset);
        AppendU32BE(body, static_cast<std::uint32_t>(item.data.size()));
      }
      children += HeifFullBox("iloc", useIdat ? 1 : 0, 0, body);
    }
    if (spec.includeIprp) {
      std::string ipco;
      for (const auto& ispe : spec.ispes) {
        std::string body;
        AppendU32BE(body, ispe.first);
        AppendU32BE(body, ispe.second);
        ipco += HeifFullBox("ispe", 0, 0, body);
      }
      std::string iprp = HeifBox("ipco", ipco);
      if (!spec.associations.empty()) {
        std::string body;
        AppendU32BE(body,
                    static_cast<std::uint32_t>(spec.associations.size()));
        for (const auto& association : spec.associations) {
          AppendU16BE(body, static_cast<std::uint16_t>(association.first));
          body.push_back(static_cast<char>(association.second.size()));
          for (const std::uint32_t propertyIndex : association.second) {
            body.push_back(
                static_cast<char>(0x80 | (propertyIndex & 0x7F)));
          }
        }
        iprp += HeifFullBox("ipma", 0, 0, body);
      }
      children += HeifFullBox("iprp", 0, 0, iprp);
    }
    if (spec.includeIdat) {
      children += HeifBox("idat", itemData);
    }
    return HeifFullBox("meta", 0, 0, children);
  };

  std::string ftyp;
  if (spec.includeFtyp) {
    std::string payload = spec.majorBrand;
    AppendU32BE(payload, 0);
    for (const std::string& brand : spec.compatibleBrands) {
      payload += brand;
    }
    ftyp = HeifBox("ftyp", payload);
  }
  std::string uuidBox;
  if (spec.includeUuidXmp) {
    static const unsigned char kXmpUuid[16] = {
        0xBE, 0x7A, 0xCF, 0xCB, 0x97, 0xA9, 0x42, 0xE8,
        0x9C, 0x71, 0x99, 0x94, 0x91, 0xE3, 0xAF, 0xAC};
    std::string payload(reinterpret_cast<const char*>(kXmpUuid), 16);
    payload += spec.xmpUuid;
    uuidBox = HeifBox("uuid", payload);
  }
  std::string meta = spec.includeMeta ? buildMeta(0) : std::string();
  std::string mdat;
  if (!itemData.empty() && !spec.includeIdat && spec.includeMdat) {
    const std::uint32_t dataStart = static_cast<std::uint32_t>(
        ftyp.size() + meta.size() + uuidBox.size() + 8);
    if (spec.includeMeta) {
      meta = buildMeta(dataStart);
    }
    mdat = HeifBox("mdat", itemData);
  }
  if (spec.metaSizeOverride != 0 && spec.includeMeta && meta.size() >= 8) {
    std::string patched = meta;
    patched[0] = static_cast<char>((spec.metaSizeOverride >> 24) & 0xFF);
    patched[1] = static_cast<char>((spec.metaSizeOverride >> 16) & 0xFF);
    patched[2] = static_cast<char>((spec.metaSizeOverride >> 8) & 0xFF);
    patched[3] = static_cast<char>(spec.metaSizeOverride & 0xFF);
    meta = patched;
  }
  return ftyp + meta + uuidBox + mdat;
}

std::string MakeHeifExifItem(const std::string& tiff, bool withSignature,
                             std::uint32_t headerOffset = 0) {
  std::string item;
  AppendU32BE(item, headerOffset);
  if (withSignature) {
    item += "Exif";
    item.push_back('\0');
    item.push_back('\0');
  }
  item += tiff;
  return item;
}

}  // namespace

namespace {

std::string PdfObject(int number, const std::string& body) {
  return std::to_string(number) + " 0 obj\n" + body + "\nendobj\n";
}

std::string PdfTrailer(const std::string& entries) {
  return "trailer\n<< " + entries + " >>\nstartxref\n0\n%%EOF\n";
}

}  // namespace

TEST_CASE("PDF Info dictionary: escapes, encodings, dates and long strings") {
  TempDirectory temp;
  std::string pdf = "%PDF-1.4\n";
  pdf += PdfObject(1, "<< /Type /Catalog /Pages 2 0 R >>");
  std::string info = "<< /Title (A \\(B\\) C \\\\ D \\101\\102)";
  info += " /Author <FEFF5F204E09>";
  info += " /Subject (Line1\\\nLine2)";
  info += " /Keywords (k1; k2)";
  info += " /CreationDate (D:20240501102030+08'00')";
  info += " /ModDate (D:20240502112131Z)";
  info += " /Creator (RenameHub Writer)";
  info += " /Producer (RH Producer) >>";
  pdf += PdfObject(5, info);
  pdf += PdfTrailer("/Size 6 /Root 1 0 R /Info 5 0 R");
  const auto path = WriteBytes(temp.path, "info.pdf", pdf);
  MetadataInfo infoOut;
  REQUIRE(ReadMetadata(path, infoOut));
  CHECK_FALSE(infoOut.encrypted);
  CHECK(infoOut.title == "A (B) C \\ D AB");
  CHECK(infoOut.author == "张三");
  CHECK(infoOut.subject == "Line1Line2");
  CHECK(infoOut.keywords == "k1; k2");
  CHECK(infoOut.created == "20240501102030");
  CHECK(infoOut.modified == "20240502112131");
  CHECK(infoOut.application == "RenameHub Writer");

  // UTF-16BE literal, UTF-16LE literal (non-standard but common), UTF-16BE hex
  // string and UTF-16LE hex string. The UTF-16LE literal uses characters whose
  // little-endian bytes contain no PDF delimiter/escape bytes.
  std::string encoded = "<< /Title (";
  encoded.append("\xFE\xFF", 2);
  encoded += Utf16Be(u"中文标题");
  encoded += ") /Author (";
  encoded += Utf16LeWithBom(u"测试");
  encoded += ") /Subject <";
  encoded += Utf16BeHex(u"主题");
  encoded += "> /Keywords <";
  encoded += Utf16LeHex(u"作者");
  encoded += "> >>";
  pdf = "%PDF-1.4\n" + PdfObject(5, encoded) +
        PdfTrailer("/Size 6 /Info 5 0 R");
  const auto utfPath = WriteBytes(temp.path, "utf16.pdf", pdf);
  MetadataInfo utfInfo;
  REQUIRE(ReadMetadata(utfPath, utfInfo));
  CHECK(utfInfo.title == "中文标题");
  CHECK(utfInfo.author == "测试");
  CHECK(utfInfo.subject == "主题");
  CHECK(utfInfo.keywords == "作者");

  // PDFDocEncoding: 0x80 bullet, 0xA0 euro, 0xE9 e-acute, 0x92 trademark;
  // a trailing NUL inside a literal string is dropped.
  std::string docBytes;
  docBytes.push_back(static_cast<char>(0x80));
  docBytes.push_back(' ');
  docBytes.push_back(static_cast<char>(0xA0));
  docBytes.push_back(' ');
  docBytes.push_back(static_cast<char>(0xE9));
  docBytes.push_back(' ');
  docBytes.push_back(static_cast<char>(0x92));
  std::string docInfo = "<< /Title (" + docBytes + ") /Author (Hello" +
                        std::string(1, '\0') + ") >>";
  pdf = "%PDF-1.4\n" + PdfObject(5, docInfo) +
        PdfTrailer("/Size 6 /Info 5 0 R");
  const auto docPath = WriteBytes(temp.path, "pdfdoc.pdf", pdf);
  MetadataInfo docInfoOut;
  REQUIRE(ReadMetadata(docPath, docInfoOut));
  CHECK(docInfoOut.title ==
        "\xE2\x80\xA2 \xE2\x82\xAC \xC3\xA9 \xE2\x84\xA2");
  CHECK(docInfoOut.author == "Hello");

  // A 100 KB Info string is truncated to 64 KiB instead of being rejected or
  // propagated unbounded.
  const std::string longTitle(100000, 'T');
  std::string longInfo =
      "<< /Title (" + longTitle + ") /Author (Long Author) >>";
  pdf = "%PDF-1.4\n" + PdfObject(5, longInfo) +
        PdfTrailer("/Size 6 /Info 5 0 R");
  const auto longPath = WriteBytes(temp.path, "long.pdf", pdf);
  MetadataInfo longOut;
  REQUIRE(ReadMetadata(longPath, longOut));
  CHECK(longOut.title.size() == 64u * 1024u);
  CHECK(longOut.title == std::string(64u * 1024u, 'T'));
  CHECK(longOut.author == "Long Author");
}

TEST_CASE("PDF Info selection: direct Info, incremental trailers and decoys") {
  TempDirectory temp;
  // Direct Info dictionary inside the trailer.
  std::string pdf = "%PDF-1.4\n" + PdfObject(1, "<< /Type /Catalog >>");
  pdf += PdfTrailer(
      "/Size 2 /Root 1 0 R /Info << /Title (Direct Title) /Author (Direct "
      "Author) >>");
  const auto direct = WriteBytes(temp.path, "direct.pdf", pdf);
  MetadataInfo directOut;
  REQUIRE(ReadMetadata(direct, directOut));
  CHECK(directOut.title == "Direct Title");
  CHECK(directOut.author == "Direct Author");

  // Incremental update: the newest trailer's /Info wins.
  pdf = "%PDF-1.4\n";
  pdf += PdfObject(5, "<< /Title (Old Title) /Author (Old Author) >>");
  pdf += PdfTrailer("/Size 6 /Info 5 0 R");
  pdf += PdfObject(7, "<< /Title (New Title) /Author (New Author) >>");
  pdf += PdfTrailer("/Size 8 /Prev 0 /Info 7 0 R");
  const auto incremental = WriteBytes(temp.path, "incremental.pdf", pdf);
  MetadataInfo incrementalOut;
  REQUIRE(ReadMetadata(incremental, incrementalOut));
  CHECK(incrementalOut.title == "New Title");
  CHECK(incrementalOut.author == "New Author");

  // No trailer: outline and stream decoys must lose against a real Info-like
  // object dictionary.
  pdf = "%PDF-1.4\n";
  pdf += PdfObject(8, "<< /Title (Outline Chapter) /Parent 9 0 R >>");
  pdf += PdfObject(9,
                   "<< /Title (Stream Decoy) /Length 0 >>\nstream\n"
                   "/Title (Inside Stream)\nendstream");
  pdf += "% /Title (Comment Fake)\n";
  pdf += PdfObject(7, "<< /Title (Real Title) /Author (Real Author) >>");
  pdf += PdfTrailer("/Size 10 /Root 1 0 R");
  const auto fallback = WriteBytes(temp.path, "fallback.pdf", pdf);
  MetadataInfo fallbackOut;
  REQUIRE(ReadMetadata(fallback, fallbackOut));
  CHECK(fallbackOut.title == "Real Title");
  CHECK(fallbackOut.author == "Real Author");

  // Minimal trailer-less PDF like the one used by rh_core_tests.
  pdf = "%PDF-1.4\n7 0 obj\n<</Title<FEFF62A5544A>/Author<FEFF5F204E09>>>>\n"
        "endobj\n%%EOF\n";
  const auto minimal = WriteBytes(temp.path, "minimal.pdf", pdf);
  MetadataInfo minimalOut;
  REQUIRE(ReadMetadata(minimal, minimalOut));
  CHECK(minimalOut.title == "报告");
  CHECK(minimalOut.author == "张三");

  // /Producer is used as the application fallback when /Creator is absent.
  pdf = "%PDF-1.4\n" +
        PdfObject(5, "<< /Title (Producer Only) /Producer (Only Producer) >>") +
        PdfTrailer("/Size 6 /Info 5 0 R");
  const auto producer = WriteBytes(temp.path, "producer.pdf", pdf);
  MetadataInfo producerOut;
  REQUIRE(ReadMetadata(producer, producerOut));
  CHECK(producerOut.application == "Only Producer");

  // An Info dictionary hidden inside an (uncompressed, fake) object stream is
  // not read: object streams are never inflated.
  const std::string objectStreamPayload =
      "7 0 << /Title (Hidden In Object Stream) /Author (Hidden) >>";
  pdf = "%PDF-1.5\n";
  pdf += PdfObject(
      6, "<< /Type /ObjStm /N 1 /First 4 /Filter /FlateDecode /Length " +
             std::to_string(objectStreamPayload.size()) + " >>\nstream\n" +
             objectStreamPayload + "\nendstream");
  pdf += PdfTrailer("/Size 7 /Root 1 0 R");
  const auto objectStream = WriteBytes(temp.path, "objstm.pdf", pdf);
  MetadataInfo objectStreamOut;
  REQUIRE(ReadMetadata(objectStream, objectStreamOut));
  CHECK(objectStreamOut.title.empty());
  CHECK(objectStreamOut.author.empty());

  // A real Info object after an object stream is still found.
  pdf += PdfObject(7, "<< /Title (After Object Stream) /Author (A) >>");
  pdf += PdfTrailer("/Size 8 /Root 1 0 R /Info 7 0 R");
  const auto afterStream = WriteBytes(temp.path, "after-objstm.pdf", pdf);
  MetadataInfo afterStreamOut;
  REQUIRE(ReadMetadata(afterStream, afterStreamOut));
  CHECK(afterStreamOut.title == "After Object Stream");
  CHECK(afterStreamOut.author == "A");
}

TEST_CASE("PDF encryption is detected and never decrypted") {
  TempDirectory temp;
  // User/owner password protected PDF: /Encrypt reference in the trailer.
  std::string pdf = "%PDF-1.4\n";
  pdf += PdfObject(
      5,
      "<< /Title (Secret Title) /Author (Secret Author) /Subject (Secret "
      "Subject) /Keywords (secret) /CreationDate (D:20240101000000Z) "
      "/ModDate (D:20240102000000Z) /Creator (Secret Creator) >>");
  pdf += PdfObject(
      6,
      "<< /Filter /Standard /V 2 /R 3 /Length 128 "
      "/O <0102030405060708090A0B0C0D0E0F10> "
      "/U <1112131415161718191A1B1C1D1E1F20> /P -4 >>");
  pdf += PdfTrailer(
      "/Size 7 /Root 1 0 R /Info 5 0 R /Encrypt 6 0 R /ID [<AABB> <CCDD>]");
  const auto encryptedRef = WriteBytes(temp.path, "encrypted-ref.pdf", pdf);
  MetadataInfo encryptedOut;
  REQUIRE(ReadMetadata(encryptedRef, encryptedOut));
  CHECK(encryptedOut.encrypted);
  CHECK(encryptedOut.title.empty());
  CHECK(encryptedOut.author.empty());
  CHECK(encryptedOut.subject.empty());
  CHECK(encryptedOut.keywords.empty());
  CHECK(encryptedOut.created.empty());
  CHECK(encryptedOut.modified.empty());
  CHECK(encryptedOut.application.empty());

  // Inline /Encrypt dictionary in the trailer.
  pdf = "%PDF-1.4\n" +
        PdfObject(5, "<< /Title (Inline Encrypted) /Author (X) >>") +
        PdfTrailer(
            "/Size 6 /Info 5 0 R /Encrypt << /Filter /Standard /V 1 /R 2 "
            "/O <00> /U <11> /P -4 >>");
  const auto inlineEncrypt =
      WriteBytes(temp.path, "encrypted-inline.pdf", pdf);
  MetadataInfo inlineOut;
  REQUIRE(ReadMetadata(inlineEncrypt, inlineOut));
  CHECK(inlineOut.encrypted);
  CHECK(inlineOut.title.empty());

  // Cross-reference stream dictionary carrying /Encrypt.
  pdf = "%PDF-1.5\n";
  pdf += PdfObject(5, "<< /Title (XRef Encrypted) /Author (X) >>");
  pdf += PdfObject(6,
                   "<< /Type /XRef /Size 7 /W [1 2 1] /Length 0 /Encrypt 7 0 "
                   "R >>\nstream\nendstream");
  pdf += PdfTrailer("/Size 7 /Root 1 0 R /Info 5 0 R");
  const auto xrefEncrypt = WriteBytes(temp.path, "encrypted-xref.pdf", pdf);
  MetadataInfo xrefOut;
  REQUIRE(ReadMetadata(xrefEncrypt, xrefOut));
  CHECK(xrefOut.encrypted);
  CHECK(xrefOut.title.empty());

  // A literal string that merely mentions /Encrypt must not mark the document
  // as encrypted.
  pdf = "%PDF-1.4\n" +
        PdfObject(5,
                  "<< /Title (Report about /Encrypt and /Info) /Author (A) >>") +
        PdfTrailer("/Size 6 /Info 5 0 R");
  const auto mention = WriteBytes(temp.path, "mention.pdf", pdf);
  MetadataInfo mentionOut;
  REQUIRE(ReadMetadata(mention, mentionOut));
  CHECK_FALSE(mentionOut.encrypted);
  CHECK(mentionOut.title == "Report about /Encrypt and /Info");
  CHECK(mentionOut.author == "A");
}

TEST_CASE("PDF corrupt, truncated and oversized inputs fail safely") {
  TempDirectory temp;
  // No %PDF- header: never guessed at.
  const auto noHeader =
      WriteBytes(temp.path, "no-header.pdf", std::string(512, 'Z'));
  MetadataInfo noHeaderOut;
  REQUIRE(ReadMetadata(noHeader, noHeaderOut));
  CHECK(noHeaderOut.title.empty());
  CHECK_FALSE(noHeaderOut.encrypted);

  // Header followed by garbage.
  const auto garbage =
      WriteBytes(temp.path, "garbage.pdf",
                 "%PDF-1.7\n" + std::string(256, '\x7F'));
  MetadataInfo garbageOut;
  REQUIRE(ReadMetadata(garbage, garbageOut));
  CHECK(garbageOut.title.empty());

  // Unterminated literal string inside an Info-like object.
  const auto unterminated =
      WriteBytes(temp.path, "unterminated.pdf",
                 "%PDF-1.4\n7 0 obj\n<< /Title (Unterminated /Author (A) >>\n"
                 "endobj\n%%EOF\n");
  MetadataInfo unterminatedOut;
  REQUIRE(ReadMetadata(unterminated, unterminatedOut));
  CHECK(unterminatedOut.title.empty());
  CHECK(unterminatedOut.author.empty());

  // Truncated in the middle of the Info dictionary.
  std::string valid = "%PDF-1.4\n";
  valid += PdfObject(
      5,
      "<< /Title (A Complete Title For Truncation) /Author (A) "
      "/CreationDate (D:20240501102030Z) >>");
  valid += PdfTrailer("/Size 6 /Info 5 0 R");
  const std::size_t cut = valid.find("Truncation");
  REQUIRE(cut != std::string::npos);
  const auto truncatedMid =
      WriteBytes(temp.path, "truncated-mid.pdf", valid.substr(0, cut + 3));
  MetadataInfo truncatedMidOut;
  REQUIRE(ReadMetadata(truncatedMid, truncatedMidOut));
  CHECK(truncatedMidOut.title.empty());
  CHECK(truncatedMidOut.author.empty());

  // Truncated after a complete Info dictionary (before endobj/trailer): the
  // complete dictionary is still usable, and nothing crashes.
  const auto truncatedAfter =
      WriteBytes(temp.path, "truncated-after.pdf",
                 "%PDF-1.4\n7 0 obj\n<< /Title (Truncated After) /Author (A) "
                 ">>");
  MetadataInfo truncatedAfterOut;
  REQUIRE(ReadMetadata(truncatedAfter, truncatedAfterOut));
  CHECK(truncatedAfterOut.title == "Truncated After");
  CHECK(truncatedAfterOut.author == "A");

  // Malformed hex string (no closing '>').
  const auto badHex =
      WriteBytes(temp.path, "bad-hex.pdf",
                 "%PDF-1.4\n7 0 obj\n<< /Title <FEFF /Author (A)\nendobj\n");
  MetadataInfo badHexOut;
  REQUIRE(ReadMetadata(badHex, badHexOut));
  CHECK(badHexOut.title.empty());

  // A 2 MiB stream before the Info object: the stream body is skipped using
  // /Length and the Info object after it is still read.
  const std::string bigStream(2u * 1024u * 1024u, 'x');
  std::string withStream = "%PDF-1.4\n";
  withStream += PdfObject(4, "<< /Length " +
                                   std::to_string(bigStream.size()) +
                                   " >>\nstream\n" + bigStream +
                                   "\nendstream");
  withStream += PdfObject(7, "<< /Title (After Huge Stream) /Author (A) >>");
  withStream += PdfTrailer("/Size 8 /Root 1 0 R /Info 7 0 R");
  const auto hugeStream = WriteBytes(temp.path, "huge-stream.pdf", withStream);
  MetadataInfo hugeStreamOut;
  REQUIRE(ReadMetadata(hugeStream, hugeStreamOut));
  CHECK(hugeStreamOut.title == "After Huge Stream");

  // Wrong /Length: the reader falls back to locating "endstream" and skips
  // the decoy /Title inside the stream body.
  std::string badLength = "%PDF-1.4\n";
  badLength += PdfObject(4,
                         "<< /Length 5 >>\nstream\n/Title (Fake In Stream)\n"
                         "endstream");
  badLength +=
      PdfObject(7, "<< /Title (After Bad Length) /Author (A) >>");
  badLength += PdfTrailer("/Size 8 /Root 1 0 R /Info 7 0 R");
  const auto badLengthPath =
      WriteBytes(temp.path, "bad-length.pdf", badLength);
  MetadataInfo badLengthOut;
  REQUIRE(ReadMetadata(badLengthPath, badLengthOut));
  CHECK(badLengthOut.title == "After Bad Length");

  // Files above the 32 MiB cap are skipped without being read.
  std::string oversized = "%PDF-1.4\n";
  oversized.append(33u * 1024u * 1024u, 'x');
  const auto oversizedPath =
      WriteBytes(temp.path, "oversized.pdf", oversized);
  MetadataInfo oversizedOut;
  REQUIRE(ReadMetadata(oversizedPath, oversizedOut));
  CHECK(oversizedOut.title.empty());
  CHECK_FALSE(oversizedOut.encrypted);
}

TEST_CASE("OOXML core.xml and app.xml properties for docx, xlsx and pptx") {
  TempDirectory temp;
  // The XML constants must match the Python-compressed samples used below.
  REQUIRE(kCoreXml.size() == 863);
  REQUIRE(kAppXml.size() == 441);
  REQUIRE(Crc32(kCoreXml) == 0x224F1007u);
  REQUIRE(Crc32(kAppXml) == 0xEC8B84BAu);

  const std::string package = BuildOoxmlPackage(kCoreXml, kAppXml);
  const auto docx = WriteBytes(temp.path, "report.docx", package);
  MetadataInfo info;
  REQUIRE(ReadMetadata(docx, info));
  CHECK_FALSE(info.encrypted);
  CHECK(info.title == "年度报告 & 计划");
  CHECK(info.author == "张三");
  CHECK(info.subject == "财务汇总");
  CHECK(info.description == "2024 年度总结 <草稿>");
  CHECK(info.keywords == "财务; 年度; 计划");
  CHECK(info.category == "报告");
  CHECK(info.created == "20240501102030");
  CHECK(info.modified == "20240502112131");
  CHECK(info.last_modified_by == "李四");
  CHECK(info.application == "Microsoft Office Word");
  CHECK(info.app_version == "16.0000");
  CHECK(info.company == "RenameHub Test Co.");
  CHECK(info.manager == "王五");

  // xlsx and pptx share the same OOXML property parts.
  const auto xlsx = WriteBytes(temp.path, "sheet.xlsx", package);
  MetadataInfo xlsxInfo;
  REQUIRE(ReadMetadata(xlsx, xlsxInfo));
  CHECK(xlsxInfo.title == "年度报告 & 计划");
  CHECK(xlsxInfo.author == "张三");
  CHECK(xlsxInfo.category == "报告");
  CHECK(xlsxInfo.application == "Microsoft Office Word");
  CHECK(xlsxInfo.company == "RenameHub Test Co.");

  const auto pptx = WriteBytes(temp.path, "slides.pptx", package);
  MetadataInfo pptxInfo;
  REQUIRE(ReadMetadata(pptx, pptxInfo));
  CHECK(pptxInfo.title == "年度报告 & 计划");
  CHECK(pptxInfo.description == "2024 年度总结 <草稿>");
  CHECK(pptxInfo.manager == "王五");
  CHECK(pptxInfo.created == "20240501102030");

  // Macro-enabled OOXML extensions share the same package layout.
  const auto docm = WriteBytes(temp.path, "macro.docm", package);
  MetadataInfo docmInfo;
  REQUIRE(ReadMetadata(docm, docmInfo));
  CHECK(docmInfo.title == "年度报告 & 计划");
  CHECK(docmInfo.category == "报告");

  // Missing properties: only the present tags are filled; self-closing tags
  // and absent app.xml yield empty fields.
  const std::string minimalCore =
      "<cp:coreProperties xmlns:cp=\"urn:cp\" xmlns:dc=\"urn:dc\">"
      "<dc:title>Only Title</dc:title><dc:creator/></cp:coreProperties>";
  const auto minimal = WriteBytes(
      temp.path, "minimal.docx", BuildOoxmlPackage(minimalCore, ""));
  MetadataInfo minimalInfo;
  REQUIRE(ReadMetadata(minimal, minimalInfo));
  CHECK(minimalInfo.title == "Only Title");
  CHECK(minimalInfo.author.empty());
  CHECK(minimalInfo.subject.empty());
  CHECK(minimalInfo.keywords.empty());
  CHECK(minimalInfo.category.empty());
  CHECK(minimalInfo.application.empty());
  CHECK(minimalInfo.company.empty());
  CHECK(minimalInfo.manager.empty());

  // app.xml without core.xml.
  const auto appOnly = WriteBytes(
      temp.path, "app-only.pptx", BuildOoxmlPackage("", kAppXml));
  MetadataInfo appOnlyInfo;
  REQUIRE(ReadMetadata(appOnly, appOnlyInfo));
  CHECK(appOnlyInfo.title.empty());
  CHECK(appOnlyInfo.application == "Microsoft Office Word");
  CHECK(appOnlyInfo.app_version == "16.0000");
  CHECK(appOnlyInfo.company == "RenameHub Test Co.");
  CHECK(appOnlyInfo.manager == "王五");

  // Pretty-printed values, XML entities and numeric character references.
  const std::string entityCore =
      "<cp:coreProperties><!-- <dc:title>Comment Title</dc:title> -->"
      "<dc:title>\n  A &amp; B &#x4E2D; &#25991;\n"
      "</dc:title><dc:creator>Caf&#xE9;</dc:creator>"
      "<dc:description>&lt;tag&gt; &quot;quoted&quot;</dc:description>"
      "</cp:coreProperties>";
  const auto entity = WriteBytes(
      temp.path, "entities.docx", BuildOoxmlPackage(entityCore, ""));
  MetadataInfo entityInfo;
  REQUIRE(ReadMetadata(entity, entityInfo));
  CHECK(entityInfo.title == "A & B 中 文");
  CHECK(entityInfo.author == "Café");
  CHECK(entityInfo.description == "<tag> \"quoted\"");

  // UTF-16LE core.xml with BOM (some producers write UTF-16 XML parts).
  const std::u16string utf16Text =
      u"<cp:coreProperties><dc:title>宽字符标题</dc:title>"
      u"<dc:creator>UTF16 Author</dc:creator></cp:coreProperties>";
  std::string utf16Core;
  utf16Core.push_back(static_cast<char>(0xFF));
  utf16Core.push_back(static_cast<char>(0xFE));
  for (const char16_t unit : utf16Text) {
    utf16Core.push_back(static_cast<char>(unit & 0xFF));
    utf16Core.push_back(static_cast<char>((unit >> 8) & 0xFF));
  }
  const auto utf16Path = WriteBytes(temp.path, "utf16-core.docx",
                                    BuildOoxmlPackage(utf16Core, ""));
  MetadataInfo utf16Info;
  REQUIRE(ReadMetadata(utf16Path, utf16Info));
  CHECK(utf16Info.title == "宽字符标题");
  CHECK(utf16Info.author == "UTF16 Author");
}

TEST_CASE("OOXML deflated entries: dynamic, fixed and stored-block DEFLATE") {
  TempDirectory temp;
  // Dynamic-Huffman deflate produced by Python zlib (level 9) for kCoreXml /
  // kAppXml. CRC32 and uncompressed size come from the same run.
  std::vector<ZipBuildEntry> entries;
  entries.push_back(StoredEntry("[Content_Types].xml", kContentTypesXml));
  entries.push_back(DeflatedEntry("docProps/core.xml",
                                  HexDecode(kCoreDeflatedHex), 863,
                                  0x224F1007u));
  entries.push_back(DeflatedEntry("docProps/app.xml",
                                  HexDecode(kAppDeflatedHex), 441,
                                  0xEC8B84BAu));
  const auto dynamic =
      WriteBytes(temp.path, "deflated.docx", BuildZip(entries));
  MetadataInfo dynamicInfo;
  REQUIRE(ReadMetadata(dynamic, dynamicInfo));
  CHECK(dynamicInfo.title == "年度报告 & 计划");
  CHECK(dynamicInfo.author == "张三");
  CHECK(dynamicInfo.description == "2024 年度总结 <草稿>");
  CHECK(dynamicInfo.created == "20240501102030");
  CHECK(dynamicInfo.application == "Microsoft Office Word");
  CHECK(dynamicInfo.company == "RenameHub Test Co.");
  CHECK(dynamicInfo.manager == "王五");

  // Fixed-Huffman deflate: "<Properties><Application>FixedApp</Application>
  // </Properties>" compressed by Python zlib (first DEFLATE byte 0xB3 ->
  // BFINAL=1, BTYPE=01).
  const std::string fixedAppXml =
      "<Properties><Application>FixedApp</Application></Properties>";
  REQUIRE(fixedAppXml.size() == 60);
  REQUIRE(Crc32(fixedAppXml) == 0x39E6BABCu);
  entries.clear();
  entries.push_back(StoredEntry("[Content_Types].xml", kContentTypesXml));
  entries.push_back(StoredEntry("docProps/core.xml", kCoreXml));
  entries.push_back(DeflatedEntry("docProps/app.xml",
                                  HexDecode(kFixedAppDeflatedHex), 60,
                                  0x39E6BABCu));
  const auto fixed =
      WriteBytes(temp.path, "fixed.docx", BuildZip(entries));
  MetadataInfo fixedInfo;
  REQUIRE(ReadMetadata(fixed, fixedInfo));
  CHECK(fixedInfo.title == "年度报告 & 计划");
  CHECK(fixedInfo.application == "FixedApp");
  CHECK(fixedInfo.company.empty());

  // Stored-block DEFLATE (BTYPE=00, multi-block because core.xml > 65535).
  const std::string bigCore =
      "<cp:coreProperties><dc:title>" + std::string(70000, 'Q') +
      "</dc:title><dc:creator>Block Author</dc:creator></cp:coreProperties>";
  entries.clear();
  entries.push_back(StoredEntry("[Content_Types].xml", kContentTypesXml));
  entries.push_back(DeflatedEntry("docProps/core.xml",
                                  DeflateRawStore(bigCore), bigCore.size(),
                                  Crc32(bigCore)));
  const auto storedBlock =
      WriteBytes(temp.path, "stored-block.docx", BuildZip(entries));
  MetadataInfo storedBlockInfo;
  REQUIRE(ReadMetadata(storedBlock, storedBlockInfo));
  CHECK(storedBlockInfo.author == "Block Author");
  CHECK(storedBlockInfo.title.size() == 64u * 1024u);
  CHECK(storedBlockInfo.title == std::string(64u * 1024u, 'Q'));

  // Bit 3 (data descriptor) in the general-purpose flags must not confuse the
  // central-directory based reader.
  const auto descriptor = WriteBytes(
      temp.path, "descriptor.docx",
      BuildOoxmlPackage(kCoreXml, kAppXml, true, 0x0008));
  MetadataInfo descriptorInfo;
  REQUIRE(ReadMetadata(descriptor, descriptorInfo));
  CHECK(descriptorInfo.title == "年度报告 & 计划");
  CHECK(descriptorInfo.application == "Microsoft Office Word");
}

TEST_CASE("OOXML corrupt, non-OOXML, encrypted and oversized packages") {
  TempDirectory temp;
  // Garbage with an OOXML extension.
  const auto garbage =
      WriteBytes(temp.path, "garbage.docx", std::string(512, '\x5A'));
  MetadataInfo garbageInfo;
  REQUIRE(ReadMetadata(garbage, garbageInfo));
  CHECK(garbageInfo.title.empty());
  CHECK_FALSE(garbageInfo.encrypted);

  const std::string package = BuildOoxmlPackage(kCoreXml, kAppXml);
  // Truncated package.
  const auto truncated = WriteBytes(temp.path, "truncated.docx",
                                    package.substr(0, package.size() / 2));
  MetadataInfo truncatedInfo;
  REQUIRE(ReadMetadata(truncated, truncatedInfo));
  CHECK(truncatedInfo.title.empty());
  CHECK(truncatedInfo.application.empty());

  // Corrupt end-of-central-directory signature.
  std::string badEocd = package;
  const std::size_t eocd =
      badEocd.rfind(std::string("PK\x05\x06", 4));
  REQUIRE(eocd != std::string::npos);
  badEocd[eocd + 2] = 'X';
  const auto badEocdPath = WriteBytes(temp.path, "bad-eocd.docx", badEocd);
  MetadataInfo badEocdInfo;
  REQUIRE(ReadMetadata(badEocdPath, badEocdInfo));
  CHECK(badEocdInfo.title.empty());

  // Corrupt central-directory entry signature.
  std::string badDirectory = package;
  const std::size_t directoryEntry =
      badDirectory.find(std::string("PK\x01\x02", 4));
  REQUIRE(directoryEntry != std::string::npos);
  badDirectory[directoryEntry] = 'X';
  const auto badDirectoryPath =
      WriteBytes(temp.path, "bad-directory.docx", badDirectory);
  MetadataInfo badDirectoryInfo;
  REQUIRE(ReadMetadata(badDirectoryPath, badDirectoryInfo));
  CHECK(badDirectoryInfo.title.empty());

  // Corrupt deflate stream (bit flip inside the compressed payload).
  std::string corruptDeflate = HexDecode(kCoreDeflatedHex);
  REQUIRE(corruptDeflate.size() > 200);
  corruptDeflate[100] = static_cast<char>(corruptDeflate[100] ^ 0xFF);
  std::vector<ZipBuildEntry> entries;
  entries.push_back(StoredEntry("[Content_Types].xml", kContentTypesXml));
  entries.push_back(DeflatedEntry("docProps/core.xml", corruptDeflate, 863,
                                  0x224F1007u));
  const auto corruptDeflatePath = WriteBytes(
      temp.path, "corrupt-deflate.docx", BuildZip(entries));
  MetadataInfo corruptDeflateInfo;
  REQUIRE(ReadMetadata(corruptDeflatePath, corruptDeflateInfo));
  CHECK(corruptDeflateInfo.title.empty());

  // CRC mismatch on a stored entry.
  ZipBuildEntry badCrc = StoredEntry("docProps/core.xml", kCoreXml);
  badCrc.crcOverride = true;
  badCrc.crc = 0x12345678u;
  entries.clear();
  entries.push_back(StoredEntry("[Content_Types].xml", kContentTypesXml));
  entries.push_back(badCrc);
  const auto badCrcPath =
      WriteBytes(temp.path, "bad-crc.docx", BuildZip(entries));
  MetadataInfo badCrcInfo;
  REQUIRE(ReadMetadata(badCrcPath, badCrcInfo));
  CHECK(badCrcInfo.title.empty());

  // A plain ZIP is not an OOXML package.
  const auto plainZip = WriteBytes(
      temp.path, "plain.zip", BuildZip({StoredEntry("readme.txt", "hello")}));
  MetadataInfo plainZipInfo;
  REQUIRE(ReadMetadata(plainZip, plainZipInfo));
  CHECK(plainZipInfo.title.empty());
  CHECK(plainZipInfo.application.empty());

  // Content types only, and core.xml without [Content_Types].xml: neither is a
  // valid OOXML package.
  const auto contentTypesOnly = WriteBytes(
      temp.path, "ct-only.docx", BuildOoxmlPackage("", ""));
  MetadataInfo ctOnlyInfo;
  REQUIRE(ReadMetadata(contentTypesOnly, ctOnlyInfo));
  CHECK(ctOnlyInfo.title.empty());

  const auto coreWithoutTypes = WriteBytes(
      temp.path, "no-types.docx",
      BuildZip({StoredEntry("docProps/core.xml", kCoreXml)}));
  MetadataInfo noTypesInfo;
  REQUIRE(ReadMetadata(coreWithoutTypes, noTypesInfo));
  CHECK(noTypesInfo.title.empty());

  // A core.xml whose root is not cp:coreProperties is ignored.
  const auto wrongRoot = WriteBytes(
      temp.path, "wrong-root.docx",
      BuildOoxmlPackage("<foo><dc:title>Not Core</dc:title></foo>", ""));
  MetadataInfo wrongRootInfo;
  REQUIRE(ReadMetadata(wrongRoot, wrongRootInfo));
  CHECK(wrongRootInfo.title.empty());

  // Oversized core.xml (1.5 MiB) is skipped; app.xml is still read.
  entries.clear();
  entries.push_back(StoredEntry("[Content_Types].xml", kContentTypesXml));
  entries.push_back(StoredEntry("docProps/core.xml",
                                std::string(1536u * 1024u, 'A')));
  entries.push_back(StoredEntry("docProps/app.xml", kAppXml));
  const auto hugeCore =
      WriteBytes(temp.path, "huge-core.docx", BuildZip(entries));
  MetadataInfo hugeCoreInfo;
  REQUIRE(ReadMetadata(hugeCore, hugeCoreInfo));
  CHECK(hugeCoreInfo.title.empty());
  CHECK(hugeCoreInfo.application == "Microsoft Office Word");

  // Declared uncompressed size above the 1 MiB limit: rejected before any
  // inflation happens.
  entries.clear();
  entries.push_back(StoredEntry("[Content_Types].xml", kContentTypesXml));
  entries.push_back(DeflatedEntry("docProps/core.xml",
                                  DeflateRawStore("tiny"), 2u * 1024u * 1024u,
                                  Crc32("tiny")));
  const auto declaredHuge = WriteBytes(
      temp.path, "declared-huge.docx", BuildZip(entries));
  MetadataInfo declaredHugeInfo;
  REQUIRE(ReadMetadata(declaredHuge, declaredHugeInfo));
  CHECK(declaredHugeInfo.title.empty());

  // Decompression bomb: the header claims 512 KiB, the stream expands to
  // 1.2 MiB of 'A'. Inflate stops at the 1 MiB output bound; nothing is
  // returned and no crash occurs.
  entries.clear();
  entries.push_back(StoredEntry("[Content_Types].xml", kContentTypesXml));
  entries.push_back(DeflatedEntry("docProps/core.xml",
                                  HexDecode(kBombDeflatedHex),
                                  512u * 1024u, 0x1E07588Eu));
  const auto bomb = WriteBytes(temp.path, "bomb.docx", BuildZip(entries));
  MetadataInfo bombInfo;
  REQUIRE(ReadMetadata(bomb, bombInfo));
  CHECK(bombInfo.title.empty());
  CHECK(bombInfo.author.empty());

  // ZIP-level encrypted entry: reported through `encrypted`, nothing parsed.
  const auto encryptedZip = WriteBytes(
      temp.path, "encrypted.docx", BuildOoxmlPackage(kCoreXml, kAppXml, true, 1));
  MetadataInfo encryptedZipInfo;
  REQUIRE(ReadMetadata(encryptedZip, encryptedZipInfo));
  CHECK(encryptedZipInfo.encrypted);
  CHECK(encryptedZipInfo.title.empty());
  CHECK(encryptedZipInfo.application.empty());

  // OLE/CFB container (password-protected OOXML or legacy binary renamed to
  // .docx): reported as encrypted and never parsed.
  std::string cfb;
  cfb.append("\xD0\xCF\x11\xE0\xA1\xB1\x1A\xE1", 8);
  cfb.append(512, '\0');
  const auto protectedDocx =
      WriteBytes(temp.path, "protected.docx", cfb);
  MetadataInfo protectedInfo;
  REQUIRE(ReadMetadata(protectedDocx, protectedInfo));
  CHECK(protectedInfo.encrypted);
  CHECK(protectedInfo.title.empty());
  CHECK(protectedInfo.created.empty());
}

namespace {

const std::uint32_t kBeijingLat[3][2] = {{39, 1}, {54, 1}, {264, 10}};
const std::uint32_t kBeijingLon[3][2] = {{116, 1}, {24, 1}, {264, 10}};
const std::uint32_t kSydneyLat[3][2] = {{33, 1}, {52, 1}, {768, 100}};
const std::uint32_t kSydneyLon[3][2] = {{151, 1}, {12, 1}, {3348, 100}};

std::string HeicXmpPacket() {
  const std::string body =
      "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">HEIC 标题</rdf:li>"
      "</rdf:Alt></dc:title>"
      "<dc:creator><rdf:Seq><rdf:li>Alice</rdf:li></rdf:Seq></dc:creator>"
      "<dc:description><rdf:Alt><rdf:li xml:lang=\"x-default\">HEIC Desc"
      "</rdf:li></rdf:Alt></dc:description>"
      "<dc:subject><rdf:Bag><rdf:li>a</rdf:li><rdf:li>b</rdf:li></rdf:Bag>"
      "</dc:subject>"
      "<dc:rights><rdf:Alt><rdf:li xml:lang=\"x-default\">HEIC (c)</rdf:li>"
      "</rdf:Alt></dc:rights>";
  const std::string attrs =
      "xmp:CreateDate=\"2024-05-01T10:20:30+08:00\" "
      "xmp:ModifyDate=\"2024-05-02T11:21:31+08:00\"";
  return XmpPacket(attrs, body);
}

}  // namespace

TEST_CASE("HEIC: EXIF item, XMP uuid box, ispe dimensions and GPS") {
  TempDirectory temp;
  const std::string tiff = MakeExifTiff(
      "N", "E", kBeijingLat, kBeijingLon, "HEIC Cam", "H1",
      "2024:05:01 10:20:30", 4032, 3024);
  REQUIRE_FALSE(tiff.empty());
  HeifSpec spec;
  spec.majorBrand = "heic";
  spec.compatibleBrands = {"mif1", "heic"};
  spec.items = {
      {1, "hvc1", "", "", ""},
      {2, "Exif", "", "", MakeHeifExifItem(tiff, true)},
  };
  spec.primaryId = 1;
  spec.ispes = {{4032, 3024}};
  spec.associations = {{1, {1}}};
  spec.irefs = {{"cdsc", 2, {1}}};
  spec.includeUuidXmp = true;
  spec.xmpUuid = HeicXmpPacket();
  const std::string heifBytes = BuildHeif(spec);
  const auto path = WriteBytes(temp.path, "photo.heic", heifBytes);
  MetadataInfo info;
  REQUIRE(ReadMetadata(path, info));
  CHECK(info.title == "HEIC 标题");
  CHECK(info.author == "Alice");
  CHECK(info.description == "HEIC Desc");
  CHECK(info.subject == "HEIC Desc");
  CHECK(info.keywords == "a; b");
  CHECK(info.copyright == "HEIC (c)");
  CHECK(info.created == "20240501102030");
  CHECK(info.modified == "20240502112131");
  CHECK(info.taken == "20240501102030");
  CHECK(info.make == "HEIC Cam");
  CHECK(info.model == "H1");
  CHECK(info.width == 4032);
  CHECK(info.height == 3024);
  CHECK(info.has_gps);
  CHECK(info.gps_latitude == doctest::Approx(39.9073333333).epsilon(1e-6));
  CHECK(info.gps_longitude == doctest::Approx(116.4073333333).epsilon(1e-6));
  CHECK(info.gps == "39.907333,116.407333");
  CHECK(info.gps_city == "Beijing");
  CHECK(info.gps_region == "Beijing");
  CHECK(info.gps_country == "China");

  // The same container behind the .heif extension.
  const auto heifPath = WriteBytes(temp.path, "photo.heif", heifBytes);
  MetadataInfo heifInfo;
  REQUIRE(ReadMetadata(heifPath, heifInfo));
  CHECK(heifInfo.title == "HEIC 标题");
  CHECK(heifInfo.make == "HEIC Cam");
  CHECK(heifInfo.width == 4032);
  CHECK(heifInfo.height == 3024);
}

TEST_CASE("HEIC variants: signature-less EXIF, idat XMP mime item and thumbnails") {
  TempDirectory temp;
  // EXIF item without the "Exif\0\0" signature: 4-byte offset + TIFF header.
  {
    const std::string tiff = MakeExifTiff(
        "N", "E", kBeijingLat, kBeijingLon, "NoSigCam", "NS1",
        "2024:05:01 10:20:30", 1200, 900);
    HeifSpec spec;
    spec.items = {
        {1, "hvc1", "", "", ""},
        {2, "Exif", "", "", MakeHeifExifItem(tiff, false)},
    };
    spec.ispes = {{1200, 900}};
    spec.irefs = {{"cdsc", 2, {1}}};
    const auto path = WriteBytes(temp.path, "nosig.heic", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.make == "NoSigCam");
    CHECK(info.model == "NS1");
    CHECK(info.width == 1200);
    CHECK(info.height == 900);
    CHECK(info.has_gps);
  }
  // XMP stored as a mime item (application/rdf+xml) in idat, construction
  // method 1 (iloc version 1).
  {
    const std::string body =
        "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">Idat XMP"
        "</rdf:li></rdf:Alt></dc:title>"
        "<dc:creator><rdf:Seq><rdf:li>Idat Author</rdf:li></rdf:Seq>"
        "</dc:creator>";
    const std::string xmp = XmpPacket("", body);
    HeifSpec spec;
    spec.items = {
        {1, "hvc1", "", "", ""},
        {2, "mime", "", "application/rdf+xml", xmp},
    };
    spec.ispes = {{800, 600}};
    spec.includeIdat = true;
    const auto path = WriteBytes(temp.path, "idat.heic", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "Idat XMP");
    CHECK(info.author == "Idat Author");
    CHECK(info.width == 800);
    CHECK(info.height == 600);
    CHECK_FALSE(info.has_gps);
    CHECK(info.make.empty());
  }
  // Multi-image file: a thumbnail (item 2) has its own EXIF (item 3) and the
  // primary image (item 1) has EXIF item 4. Only the primary item's metadata
  // and dimensions are used.
  {
    const std::string thumbTiff = MakeExifTiff(
        "N", "E", kBeijingLat, kBeijingLon, "ThumbCam", "T1",
        "2024:05:01 10:20:30", 320, 240);
    const std::string primaryTiff = MakeExifTiff(
        "N", "E", kBeijingLat, kBeijingLon, "PrimaryCam", "P1",
        "2024:05:01 10:20:30", 4032, 3024);
    HeifSpec spec;
    spec.items = {
        {1, "hvc1", "", "", ""},
        {2, "hvc1", "", "", ""},
        {3, "Exif", "", "", MakeHeifExifItem(thumbTiff, true)},
        {4, "Exif", "", "", MakeHeifExifItem(primaryTiff, true)},
    };
    spec.primaryId = 1;
    spec.ispes = {{4032, 3024}, {320, 240}};
    spec.associations = {{1, {1}}, {2, {2}}};
    spec.irefs = {{"cdsc", 3, {2}}, {"cdsc", 4, {1}}};
    const auto path = WriteBytes(temp.path, "multi.heic", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.make == "PrimaryCam");
    CHECK(info.model == "P1");
    CHECK(info.width == 4032);
    CHECK(info.height == 3024);
  }
  // No ipma associations: fall back to the first ispe property.
  {
    const std::string tiff = MakeExifTiff(
        "N", "E", kBeijingLat, kBeijingLon, "FallbackCam", "F1",
        "2024:05:01 10:20:30", 640, 480);
    HeifSpec spec;
    spec.items = {
        {1, "hvc1", "", "", ""},
        {2, "Exif", "", "", MakeHeifExifItem(tiff, true)},
    };
    spec.ispes = {{640, 480}};
    spec.associations.clear();
    const auto path =
        WriteBytes(temp.path, "no-ipma.heic", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.make == "FallbackCam");
    CHECK(info.width == 640);
    CHECK(info.height == 480);
  }
  // Primary item is not associated with any property: first ispe is used.
  {
    HeifSpec spec;
    spec.items = {{1, "hvc1", "", "", ""}, {2, "hvc1", "", "", ""}};
    spec.primaryId = 1;
    spec.ispes = {{4032, 3024}, {320, 240}};
    spec.associations = {{2, {2}}};
    const auto path =
        WriteBytes(temp.path, "unassociated.heic", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.width == 4032);
    CHECK(info.height == 3024);
  }
  // No ispe at all and no EXIF dimensions: width/height stay zero.
  {
    HeifSpec spec;
    spec.items = {{1, "hvc1", "", "", ""}};
    spec.ispes.clear();
    spec.associations.clear();
    const auto path =
        WriteBytes(temp.path, "no-ispe.heic", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.width == 0);
    CHECK(info.height == 0);
  }
}

TEST_CASE("AVIF: still-image EXIF/XMP and Tokyo/Sydney reverse lookup") {
  TempDirectory temp;
  // AVIF still image: EXIF in mdat, XMP as a mime item, ispe 640x480.
  {
    const std::string sydneyTiff = MakeExifTiff(
        "S", "E", kSydneyLat, kSydneyLon, "AVIF Cam", "A1",
        "2024:05:01 10:20:30", 640, 480);
    const std::string body =
        "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">AVIF 标题"
        "</rdf:li></rdf:Alt></dc:title>"
        "<dc:creator><rdf:Seq><rdf:li>Bob</rdf:li></rdf:Seq></dc:creator>";
    const std::string xmp = XmpPacket("", body);
    HeifSpec spec;
    spec.majorBrand = "avif";
    spec.compatibleBrands = {"mif1", "avif"};
    spec.items = {
        {1, "av01", "", "", ""},
        {2, "Exif", "", "", MakeHeifExifItem(sydneyTiff, true)},
        {3, "mime", "", "application/rdf+xml", xmp},
    };
    spec.ispes = {{640, 480}};
    spec.associations = {{1, {1}}};
    spec.irefs = {{"cdsc", 2, {1}}, {"cdsc", 3, {1}}};
    const std::string avifBytes = BuildHeif(spec);
    const auto path = WriteBytes(temp.path, "still.avif", avifBytes);
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "AVIF 标题");
    CHECK(info.author == "Bob");
    CHECK(info.make == "AVIF Cam");
    CHECK(info.model == "A1");
    CHECK(info.width == 640);
    CHECK(info.height == 480);
    CHECK(info.has_gps);
    CHECK(info.gps_latitude == doctest::Approx(-33.8688).epsilon(1e-6));
    CHECK(info.gps_longitude == doctest::Approx(151.2093).epsilon(1e-6));
    CHECK(info.gps_city == "Sydney");
    CHECK(info.gps_region == "New South Wales");
    CHECK(info.gps_country == "Australia");

    // Sequence extension .avifs uses the same still-image reader.
    const auto avifsPath = WriteBytes(temp.path, "still.avifs", avifBytes);
    MetadataInfo avifsInfo;
    REQUIRE(ReadMetadata(avifsPath, avifsInfo));
    CHECK(avifsInfo.title == "AVIF 标题");
    CHECK(avifsInfo.gps_city == "Sydney");
  }
  // AVIF sequence brand (avis): metadata of the primary item is still read;
  // XMP uuid with Tokyo GPS coordinates.
  {
    const std::string body =
        "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">AVIF 序列"
        "</rdf:li></rdf:Alt></dc:title>";
    const std::string attrs =
        "exif:GPSLatitude=\"35,41.772N\" "
        "exif:GPSLongitude=\"139,41.178E\"";
    HeifSpec spec;
    spec.majorBrand = "avis";
    spec.compatibleBrands = {"mif1", "avis"};
    spec.items = {{1, "av01", "", "", ""}};
    spec.ispes = {{1920, 1080}};
    spec.associations = {{1, {1}}};
    spec.includeUuidXmp = true;
    spec.xmpUuid = XmpPacket(attrs, body);
    const auto path = WriteBytes(temp.path, "sequence.avif", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "AVIF 序列");
    CHECK(info.width == 1920);
    CHECK(info.height == 1080);
    CHECK(info.has_gps);
    CHECK(info.gps_latitude == doctest::Approx(35.6962).epsilon(1e-4));
    CHECK(info.gps_longitude == doctest::Approx(139.6863).epsilon(1e-4));
    CHECK(info.gps_city == "Tokyo");
    CHECK(info.gps_country == "Japan");
  }
}

TEST_CASE("HEIC/AVIF malformed and truncated containers fail safely") {
  TempDirectory temp;
  const std::string tiff = MakeExifTiff(
      "N", "E", kBeijingLat, kBeijingLon, "SafeCam", "S1",
      "2024:05:01 10:20:30", 4032, 3024);
  HeifSpec base;
  base.items = {
      {1, "hvc1", "", "", ""},
      {2, "Exif", "", "", MakeHeifExifItem(tiff, true)},
  };
  base.ispes = {{4032, 3024}};
  base.associations = {{1, {1}}};
  base.irefs = {{"cdsc", 2, {1}}};
  base.includeUuidXmp = true;
  base.xmpUuid = HeicXmpPacket();
  const std::string valid = BuildHeif(base);
  REQUIRE(valid.size() > 200);

  // No meta box at all.
  {
    HeifSpec spec = base;
    spec.includeMeta = false;
    spec.includeUuidXmp = false;
    const auto path =
        WriteBytes(temp.path, "no-meta.heic", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title.empty());
    CHECK(info.make.empty());
    CHECK(info.width == 0);
  }
  // Unrecognized brand: an MP4-branded file with a .heic extension is ignored.
  {
    HeifSpec spec = base;
    spec.majorBrand = "isom";
    spec.compatibleBrands = {"isom", "mp42"};
    const auto path =
        WriteBytes(temp.path, "wrong-brand.heic", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title.empty());
    CHECK(info.make.empty());
    CHECK(info.width == 0);
  }
  // Truncated inside the meta box.
  {
    const std::size_t ftypSize =
        8 + 4 + 4 + 4 * base.compatibleBrands.size();
    const auto path = WriteBytes(temp.path, "truncated-meta.heic",
                                 valid.substr(0, ftypSize + 20));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title.empty());
    CHECK(info.make.empty());
    CHECK(info.width == 0);
  }
  // mdat removed: iloc offsets point past EOF. XMP uuid (before mdat) is still
  // read, EXIF is skipped safely.
  {
    const std::size_t mdat = valid.rfind("mdat");
    REQUIRE(mdat != std::string::npos);
    const auto path = WriteBytes(temp.path, "no-mdat.heic",
                                 valid.substr(0, mdat - 4));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "HEIC 标题");
    CHECK(info.make.empty());
    CHECK_FALSE(info.has_gps);
    CHECK(info.width == 4032);
  }
  // Bogus meta box size far beyond the file size.
  {
    HeifSpec spec = base;
    spec.metaSizeOverride = 100u * 1024u * 1024u;
    const auto path =
        WriteBytes(temp.path, "huge-meta.heic", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title.empty());
    CHECK(info.make.empty());
    CHECK(info.width == 0);
  }
  // Malformed XMP packet: title ignored, dimensions still read.
  {
    HeifSpec spec = base;
    spec.items = {{1, "hvc1", "", "", ""}};
    spec.irefs.clear();
    spec.xmpUuid =
        "<x:xmpmeta><rdf:RDF><rdf:Description><dc:title>Broken";
    const auto path =
        WriteBytes(temp.path, "bad-xmp.heic", BuildHeif(spec));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title.empty());
    CHECK(info.author.empty());
    CHECK(info.width == 4032);
    CHECK(info.height == 3024);
  }
  // Garbage, empty and too-short files.
  {
    const auto garbage = WriteBytes(temp.path, "garbage.avif",
                                    std::string(256, '\x33'));
    MetadataInfo garbageInfo;
    REQUIRE(ReadMetadata(garbage, garbageInfo));
    CHECK(garbageInfo.title.empty());
    CHECK(garbageInfo.width == 0);

    const auto empty = WriteBytes(temp.path, "empty.heic", "");
    MetadataInfo emptyInfo;
    REQUIRE(ReadMetadata(empty, emptyInfo));
    CHECK(emptyInfo.title.empty());
    CHECK(emptyInfo.width == 0);

    const auto tiny = WriteBytes(temp.path, "tiny.avif", "ftyp");
    MetadataInfo tinyInfo;
    REQUIRE(ReadMetadata(tiny, tinyInfo));
    CHECK(tinyInfo.title.empty());
  }
}

TEST_CASE("image boundary: no EXIF, truncated JPEG and malformed TIFF") {
  TempDirectory temp;
  // JPEG with XMP only (no EXIF): descriptive tags come from XMP, camera/GPS
  // fields stay empty.
  const std::string xmp =
      XmpPacket("",
                "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">XMP Only"
                "</rdf:li></rdf:Alt></dc:title>"
                "<dc:creator><rdf:Seq><rdf:li>NoExif Author</rdf:li></rdf:Seq>"
                "</dc:creator>");
  const auto xmpOnly =
      WriteBytes(temp.path, "xmp-only.jpg", WrapJpegXmp(xmp));
  MetadataInfo xmpInfo;
  REQUIRE(ReadMetadata(xmpOnly, xmpInfo));
  CHECK(xmpInfo.title == "XMP Only");
  CHECK(xmpInfo.author == "NoExif Author");
  CHECK(xmpInfo.make.empty());
  CHECK(xmpInfo.model.empty());
  CHECK_FALSE(xmpInfo.has_gps);
  CHECK(xmpInfo.width == 0);

  // JPEG without any metadata segment.
  const auto plain =
      WriteBytes(temp.path, "plain.jpg", std::string("\xFF\xD8\xFF\xD9", 4));
  MetadataInfo plainInfo;
  REQUIRE(ReadMetadata(plain, plainInfo));
  CHECK(plainInfo.title.empty());
  CHECK(plainInfo.make.empty());
  CHECK_FALSE(plainInfo.has_gps);

  // Truncated JPEG: cut in the middle of the EXIF APP1 payload and right after
  // the SOI marker. Neither may crash or invent metadata.
  const std::string tiff = MakeExifTiff(
      "N", "E", kBeijingLat, kBeijingLon, "TruncCam", "TC1",
      "2024:05:01 10:20:30", 4032, 3024);
  const std::string fullJpeg = WrapJpegExif(tiff);
  const auto truncatedHalf = WriteBytes(temp.path, "truncated-half.jpg",
                                        fullJpeg.substr(0, fullJpeg.size() / 2));
  MetadataInfo truncatedHalfInfo;
  REQUIRE(ReadMetadata(truncatedHalf, truncatedHalfInfo));
  CHECK(truncatedHalfInfo.make.empty());
  CHECK_FALSE(truncatedHalfInfo.has_gps);
  CHECK(truncatedHalfInfo.taken.empty());

  const auto truncatedHead =
      WriteBytes(temp.path, "truncated-head.jpg", fullJpeg.substr(0, 10));
  MetadataInfo truncatedHeadInfo;
  REQUIRE(ReadMetadata(truncatedHead, truncatedHeadInfo));
  CHECK(truncatedHeadInfo.make.empty());

  // APP1 segment claims 65533 bytes of payload but the file ends early.
  std::string lyingSegment;
  lyingSegment.push_back(static_cast<char>(0xFF));
  lyingSegment.push_back(static_cast<char>(0xD8));
  lyingSegment.push_back(static_cast<char>(0xFF));
  lyingSegment.push_back(static_cast<char>(0xE1));
  AppendU16BE(lyingSegment, 0xFFFF);
  lyingSegment += "Exif";
  lyingSegment.push_back('\0');
  lyingSegment.push_back('\0');
  lyingSegment += tiff;
  lyingSegment.push_back(static_cast<char>(0xFF));
  lyingSegment.push_back(static_cast<char>(0xD9));
  const auto lyingPath =
      WriteBytes(temp.path, "lying-segment.jpg", lyingSegment);
  MetadataInfo lyingInfo;
  REQUIRE(ReadMetadata(lyingPath, lyingInfo));
  CHECK(lyingInfo.make.empty());
  CHECK_FALSE(lyingInfo.has_gps);

  // TIFF with a valid header but truncated IFD.
  const std::string smallTiff = MakeTiffSingleAscii(0x010E, "hello");
  const auto truncatedTiff = WriteBytes(
      temp.path, "truncated.tif", smallTiff.substr(0, 20));
  MetadataInfo truncatedTiffInfo;
  REQUIRE(ReadMetadata(truncatedTiff, truncatedTiffInfo));
  CHECK(truncatedTiffInfo.description.empty());

  // TIFF whose IFD0 offset points past the end of the file.
  std::string badIfdOffset;
  badIfdOffset += "II";
  AppendU16LE(badIfdOffset, 42);
  AppendU32LE(badIfdOffset, 1000);
  badIfdOffset.append(32, '\0');
  const auto badIfdPath =
      WriteBytes(temp.path, "bad-ifd.tif", badIfdOffset);
  MetadataInfo badIfdInfo;
  REQUIRE(ReadMetadata(badIfdPath, badIfdInfo));
  CHECK(badIfdInfo.title.empty());
  CHECK(badIfdInfo.description.empty());

  // TIFF with an absurd IFD entry count.
  std::string hugeCount;
  hugeCount += "II";
  AppendU16LE(hugeCount, 42);
  AppendU32LE(hugeCount, 8);
  AppendU16LE(hugeCount, 60000);
  hugeCount.append(64, '\0');
  const auto hugeCountPath =
      WriteBytes(temp.path, "huge-count.tif", hugeCount);
  MetadataInfo hugeCountInfo;
  REQUIRE(ReadMetadata(hugeCountPath, hugeCountInfo));
  CHECK(hugeCountInfo.description.empty());

  // TIFF whose ASCII value offset points past the end of the file.
  std::string badValueOffset;
  badValueOffset += "II";
  AppendU16LE(badValueOffset, 42);
  AppendU32LE(badValueOffset, 8);
  AppendU16LE(badValueOffset, 1);
  AppendIfdEntry(badValueOffset, 0x010E, 2, 100, 999999, true);
  AppendU32LE(badValueOffset, 0);
  const auto badValuePath =
      WriteBytes(temp.path, "bad-value.tif", badValueOffset);
  MetadataInfo badValueInfo;
  REQUIRE(ReadMetadata(badValuePath, badValueInfo));
  CHECK(badValueInfo.description.empty());

  // JPEG with a corrupt TIFF block (wrong byte order magic).
  std::string corruptTiff = tiff;
  corruptTiff[0] = 'X';
  corruptTiff[1] = 'Y';
  const auto corruptExif =
      WriteBytes(temp.path, "corrupt-exif.jpg", WrapJpegExif(corruptTiff));
  MetadataInfo corruptExifInfo;
  REQUIRE(ReadMetadata(corruptExif, corruptExifInfo));
  CHECK(corruptExifInfo.make.empty());
  CHECK_FALSE(corruptExifInfo.has_gps);
}

TEST_CASE("image boundary: oversized metadata fields are clamped to 64 KiB") {
  TempDirectory temp;
  // 100 KB EXIF ImageDescription -> clamped to 64 KiB.
  const std::string hugeDescription(100000, 'A');
  const auto tiffDescription = WriteBytes(
      temp.path, "huge-description.tif",
      MakeTiffSingleAscii(0x010E, hugeDescription));
  MetadataInfo descriptionInfo;
  REQUIRE(ReadMetadata(tiffDescription, descriptionInfo));
  CHECK(descriptionInfo.description.size() == 64u * 1024u);
  CHECK(descriptionInfo.description == std::string(64u * 1024u, 'A'));
  CHECK(descriptionInfo.title.empty());

  // 70 KB EXIF DocumentName -> title clamped to 64 KiB.
  const auto tiffTitle = WriteBytes(
      temp.path, "huge-title.tif",
      MakeTiffSingleAscii(0x010D, std::string(70000, 'B')));
  MetadataInfo titleInfo;
  REQUIRE(ReadMetadata(tiffTitle, titleInfo));
  CHECK(titleInfo.title.size() == 64u * 1024u);
  CHECK(titleInfo.title == std::string(64u * 1024u, 'B'));

  // 100 KB PNG iTXt Title -> clamped to 64 KiB.
  const auto pngTitle = WriteBytes(
      temp.path, "huge-title.png",
      MakePng({{"iTXt", PngItxtPayload("Title", std::string(100000, 'C'))}}));
  MetadataInfo pngTitleInfo;
  REQUIRE(ReadMetadata(pngTitle, pngTitleInfo));
  CHECK(pngTitleInfo.title.size() == 64u * 1024u);
  CHECK(pngTitleInfo.title == std::string(64u * 1024u, 'C'));

  // Clamping never splits a UTF-8 sequence: 65535 ASCII bytes followed by a
  // 3-byte CJK character at the 64 KiB boundary drops the whole character.
  const std::string boundaryTitle = std::string(65535, 'D') + "中";
  const auto pngBoundary = WriteBytes(
      temp.path, "boundary.png",
      MakePng({{"iTXt", PngItxtPayload("Title", boundaryTitle)}}));
  MetadataInfo boundaryInfo;
  REQUIRE(ReadMetadata(pngBoundary, boundaryInfo));
  CHECK(boundaryInfo.title.size() == 65535);
  CHECK(boundaryInfo.title == std::string(65535, 'D'));

  // Oversized XMP description carried in a PNG iTXt packet is clamped too.
  const std::string hugeXmp = XmpPacket(
      "", "<dc:description><rdf:Alt><rdf:li xml:lang=\"x-default\">" +
              std::string(100000, 'E') + "</rdf:li></rdf:Alt></dc:description>");
  const auto pngXmp = WriteBytes(
      temp.path, "huge-xmp.png",
      MakePng({{"iTXt", PngItxtPayload("XML:com.adobe.xmp", hugeXmp)}}));
  MetadataInfo pngXmpInfo;
  REQUIRE(ReadMetadata(pngXmp, pngXmpInfo));
  CHECK(pngXmpInfo.description.size() == 64u * 1024u);
  CHECK(pngXmpInfo.description == std::string(64u * 1024u, 'E'));
}

TEST_CASE("IPTC illegal or unknown character sets fall back safely") {
  TempDirectory temp;
  // Unknown escape sequence + valid UTF-8: UTF-8 is still recognised.
  {
    std::string iptc = IptcDataset(1, 90, "\x1B%X");
    iptc += IptcDataset(2, 5, "非法字符集标题");
    const auto path =
        WriteBytes(temp.path, "iptc-unknown.jpg", WrapJpegIptc(iptc));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "非法字符集标题");
  }
  // Declared UTF-8 but the payload is not valid UTF-8: Latin-1 fallback.
  {
    std::string iptc = IptcDataset(1, 90, "\x1B%G");
    iptc += IptcDataset(2, 5, std::string("\xE9", 1));
    const auto path =
        WriteBytes(temp.path, "iptc-bad-utf8.jpg", WrapJpegIptc(iptc));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "é");
  }
  // Declared ISO-8859-1 but the payload is valid UTF-8: valid UTF-8 wins.
  {
    std::string iptc = IptcDataset(1, 90, "\x1B%@");
    iptc += IptcDataset(2, 5, "中文标题");
    const auto path =
        WriteBytes(temp.path, "iptc-latin1-declared.jpg", WrapJpegIptc(iptc));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "中文标题");
  }
  // Declared UTF-8 with bytes that are invalid UTF-8 (0xFF 0xFE) -> Latin-1.
  {
    std::string iptc = IptcDataset(1, 90, "\x1B%G");
    iptc += IptcDataset(2, 5, std::string("\xFF\xFE", 2));
    const auto path =
        WriteBytes(temp.path, "iptc-invalid-bytes.jpg", WrapJpegIptc(iptc));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "ÿþ");
  }
  // No charset dataset at all: auto-detect (UTF-8 valid, else Latin-1).
  {
    std::string iptc = IptcDataset(2, 5, "无字符集声明");
    iptc += IptcDataset(2, 80, "Author One");
    const auto path =
        WriteBytes(temp.path, "iptc-no-charset.jpg", WrapJpegIptc(iptc));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "无字符集声明");
    CHECK(info.author == "Author One");
  }
  // Invalid UTF-8 sequence 0xC3 0x28 -> Latin-1 "Ã(".
  {
    std::string iptc = IptcDataset(1, 90, "\x1B%Q");
    iptc += IptcDataset(2, 5, std::string("\xC3\x28", 2));
    const auto path =
        WriteBytes(temp.path, "iptc-invalid-seq.jpg", WrapJpegIptc(iptc));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "Ã(");
  }
  // Truncated dataset after a valid one: the valid prefix is kept.
  {
    std::string iptc = IptcDataset(2, 5, "Prefix Title");
    iptc += std::string("\x1C\x02\x78\x01\x00", 5);  // claims 256 bytes
    const auto path =
        WriteBytes(temp.path, "iptc-truncated.jpg", WrapJpegIptc(iptc));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "Prefix Title");
    CHECK(info.description.empty());
  }
}

TEST_CASE("PNG compressed iTXt and zTXt are inflated with bounded output") {
  TempDirectory temp;
  // Compressed iTXt carrying an XMP packet.
  {
    const std::string xmp = XmpPacket(
        "", "<dc:title><rdf:Alt><rdf:li xml:lang=\"x-default\">Compressed "
            "XMP</rdf:li></rdf:Alt></dc:title>"
            "<dc:creator><rdf:Seq><rdf:li>Zip Author</rdf:li></rdf:Seq>"
            "</dc:creator>");
    const auto path = WriteBytes(
        temp.path, "compressed-itxt.png",
        MakePng({{"iTXt", PngItxtPayload("XML:com.adobe.xmp",
                                         ZlibStore(xmp), true)}}));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "Compressed XMP");
    CHECK(info.author == "Zip Author");
  }
  // zTXt Title, Author and Keywords.
  {
    const auto path = WriteBytes(
        temp.path, "ztxt.png",
        MakePng({
            {"zTXt", PngZtxtPayload("Title", ZlibStore("Ztxt Title"))},
            {"zTXt", PngZtxtPayload("Author", ZlibStore("Ztxt Author"))},
            {"zTXt", PngZtxtPayload("Keywords", ZlibStore("one; two"))},
        }));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title == "Ztxt Title");
    CHECK(info.author == "Ztxt Author");
    CHECK(info.keywords == "one; two");
  }
  // Unsupported zTXt compression method (only method 0 is defined).
  {
    const auto path = WriteBytes(
        temp.path, "ztxt-method.png",
        MakePng({{"zTXt", PngZtxtPayload("Title", ZlibStore("Bad Method"), 1)}}));
    MetadataInfo info;
    REQUIRE(ReadMetadata(path, info));
    CHECK(info.title.empty());
  }
  // Corrupt zlib data, bad Adler-32 checksum and corrupt compressed iTXt are
  // all skipped without crashing.
  {
    const auto garbage = WriteBytes(
        temp.path, "ztxt-garbage.png",
        MakePng({{"zTXt", PngZtxtPayload("Title", "not-a-zlib-stream")}}));
    MetadataInfo garbageInfo;
    REQUIRE(ReadMetadata(garbage, garbageInfo));
    CHECK(garbageInfo.title.empty());

    std::string badAdler = ZlibStore("Bad Adler Title");
    badAdler.back() = static_cast<char>(badAdler.back() ^ 0x01);
    const auto badAdlerPath = WriteBytes(
        temp.path, "ztxt-bad-adler.png",
        MakePng({{"zTXt", PngZtxtPayload("Title", badAdler)}}));
    MetadataInfo badAdlerInfo;
    REQUIRE(ReadMetadata(badAdlerPath, badAdlerInfo));
    CHECK(badAdlerInfo.title.empty());

    const auto badItxt = WriteBytes(
        temp.path, "itxt-garbage.png",
        MakePng({{"iTXt", PngItxtPayload("Title", "not-zlib", true)}}));
    MetadataInfo badItxtInfo;
    REQUIRE(ReadMetadata(badItxt, badItxtInfo));
    CHECK(badItxtInfo.title.empty());
  }
  // Large compressed values: multi-block inflate succeeds and the result is
  // clamped to 64 KiB.
  {
    const auto ztxtLarge = WriteBytes(
        temp.path, "ztxt-large.png",
        MakePng({{"zTXt",
                  PngZtxtPayload("Title", ZlibStore(std::string(100000, 'Z')))}}));
    MetadataInfo ztxtLargeInfo;
    REQUIRE(ReadMetadata(ztxtLarge, ztxtLargeInfo));
    CHECK(ztxtLargeInfo.title.size() == 64u * 1024u);
    CHECK(ztxtLargeInfo.title == std::string(64u * 1024u, 'Z'));

    const auto itxtLarge = WriteBytes(
        temp.path, "itxt-large.png",
        MakePng({{"iTXt", PngItxtPayload(
                              "Title", ZlibStore(std::string(100000, 'Y')),
                              true)}}));
    MetadataInfo itxtLargeInfo;
    REQUIRE(ReadMetadata(itxtLarge, itxtLargeInfo));
    CHECK(itxtLargeInfo.title.size() == 64u * 1024u);
    CHECK(itxtLargeInfo.title == std::string(64u * 1024u, 'Y'));
  }
}

TEST_CASE("GPS reverse lookup boundaries and invalid coordinates") {
  TempDirectory temp;
  // Auckland at 174.763333E: 245 km north is inside the 250 km radius, 255 km
  // north is outside it (no other city is nearby).
  const std::uint32_t aucklandLon[3][2] = {{174, 1}, {45, 1}, {48, 1}};
  const std::uint32_t insideLat[3][2] = {{34, 1}, {38, 1}, {42, 1}};
  const std::string insideTiff =
      MakeExifTiff("S", "E", insideLat, aucklandLon, "Cam", "M1",
                   "2024:05:01 10:20:30", 100, 100);
  const auto inside = WriteBytes(temp.path, "auckland-inside.jpg",
                                 WrapJpegExif(insideTiff));
  MetadataInfo insideInfo;
  REQUIRE(ReadMetadata(inside, insideInfo));
  CHECK(insideInfo.has_gps);
  CHECK(insideInfo.gps_latitude == doctest::Approx(-34.645).epsilon(1e-6));
  CHECK(insideInfo.gps_longitude ==
        doctest::Approx(174.7633333333).epsilon(1e-6));
  CHECK(insideInfo.gps == "-34.645000,174.763333");
  CHECK(insideInfo.gps_city == "Auckland");
  CHECK(insideInfo.gps_region == "Auckland");
  CHECK(insideInfo.gps_country == "New Zealand");

  const std::uint32_t outsideLat[3][2] = {{34, 1}, {33, 1}, {18, 1}};
  const std::string outsideTiff =
      MakeExifTiff("S", "E", outsideLat, aucklandLon, "Cam", "M1",
                   "2024:05:01 10:20:30", 100, 100);
  const auto outside = WriteBytes(temp.path, "auckland-outside.jpg",
                                  WrapJpegExif(outsideTiff));
  MetadataInfo outsideInfo;
  REQUIRE(ReadMetadata(outside, outsideInfo));
  CHECK(outsideInfo.has_gps);
  CHECK(outsideInfo.gps_latitude == doctest::Approx(-34.555).epsilon(1e-6));
  CHECK(outsideInfo.gps_city.empty());
  CHECK(outsideInfo.gps_region.empty());
  CHECK(outsideInfo.gps_country.empty());

  // Out-of-range coordinates are rejected: latitude 91N, longitude 181E.
  const std::uint32_t zeroLon[3][2] = {{0, 1}, {0, 1}, {0, 1}};
  const std::uint32_t lat91[3][2] = {{91, 1}, {0, 1}, {0, 1}};
  const std::string lat91Tiff =
      MakeExifTiff("N", "E", lat91, zeroLon, "Cam", "M1",
                   "2024:05:01 10:20:30", 100, 100);
  const auto lat91Path =
      WriteBytes(temp.path, "lat91.jpg", WrapJpegExif(lat91Tiff));
  MetadataInfo lat91Info;
  REQUIRE(ReadMetadata(lat91Path, lat91Info));
  CHECK_FALSE(lat91Info.has_gps);
  CHECK(lat91Info.gps.empty());
  CHECK(lat91Info.gps_city.empty());

  const std::uint32_t zeroLat[3][2] = {{0, 1}, {0, 1}, {0, 1}};
  const std::uint32_t lon181[3][2] = {{181, 1}, {0, 1}, {0, 1}};
  const std::string lon181Tiff =
      MakeExifTiff("N", "E", zeroLat, lon181, "Cam", "M1",
                   "2024:05:01 10:20:30", 100, 100);
  const auto lon181Path =
      WriteBytes(temp.path, "lon181.jpg", WrapJpegExif(lon181Tiff));
  MetadataInfo lon181Info;
  REQUIRE(ReadMetadata(lon181Path, lon181Info));
  CHECK_FALSE(lon181Info.has_gps);
  CHECK(lon181Info.gps.empty());

  // North pole and the antimeridian are valid coordinates with no nearby city.
  const std::uint32_t poleLat[3][2] = {{90, 1}, {0, 1}, {0, 1}};
  const std::string poleTiff =
      MakeExifTiff("N", "E", poleLat, zeroLon, "Cam", "M1",
                   "2024:05:01 10:20:30", 100, 100);
  const auto polePath =
      WriteBytes(temp.path, "pole.jpg", WrapJpegExif(poleTiff));
  MetadataInfo poleInfo;
  REQUIRE(ReadMetadata(polePath, poleInfo));
  CHECK(poleInfo.has_gps);
  CHECK(poleInfo.gps == "90.000000,0.000000");
  CHECK(poleInfo.gps_city.empty());

  const std::uint32_t lon180[3][2] = {{180, 1}, {0, 1}, {0, 1}};
  const std::string datelineTiff =
      MakeExifTiff("N", "E", zeroLat, lon180, "Cam", "M1",
                   "2024:05:01 10:20:30", 100, 100);
  const auto datelinePath =
      WriteBytes(temp.path, "dateline.jpg", WrapJpegExif(datelineTiff));
  MetadataInfo datelineInfo;
  REQUIRE(ReadMetadata(datelinePath, datelineInfo));
  CHECK(datelineInfo.has_gps);
  CHECK(datelineInfo.gps == "0.000000,180.000000");
  CHECK(datelineInfo.gps_city.empty());
  CHECK(datelineInfo.gps_country.empty());
}
