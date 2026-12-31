// Minimal, structurally valid headers for the formats the identification
// engine recognizes. Used as fuzz seeds (fuzz_identify) and by the unit tests,
// which check the expected format key for each sample.
#pragma once

#include "core/bytes.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace packer::fuzz {

struct IdentifySample {
    std::string name; // file name given to the classifier
    Bytes bytes;
    std::string expected; // expected format key
};

inline Bytes bytes_of(std::string_view s) {
    return Bytes(s.begin(), s.end());
}

inline Bytes with_size(Bytes b, std::size_t n, std::uint8_t fill = 0) {
    if (b.size() < n)
        b.resize(n, fill);
    return b;
}

inline void put_le16(Bytes& b, std::size_t o, std::uint16_t v) {
    b[o] = static_cast<std::uint8_t>(v);
    b[o + 1] = static_cast<std::uint8_t>(v >> 8);
}
inline void put_le32(Bytes& b, std::size_t o, std::uint32_t v) {
    put_le16(b, o, static_cast<std::uint16_t>(v));
    put_le16(b, o + 2, static_cast<std::uint16_t>(v >> 16));
}
inline void put_be16(Bytes& b, std::size_t o, std::uint16_t v) {
    b[o] = static_cast<std::uint8_t>(v >> 8);
    b[o + 1] = static_cast<std::uint8_t>(v);
}

inline Bytes zip_with_first_member(std::string_view name, std::string_view content) {
    Bytes b(30, 0);
    b[0] = 'P', b[1] = 'K', b[2] = 3, b[3] = 4;
    put_le16(b, 4, 20);
    put_le16(b, 26, static_cast<std::uint16_t>(name.size()));
    b.insert(b.end(), name.begin(), name.end());
    b.insert(b.end(), content.begin(), content.end());
    return b;
}

inline Bytes tar_header(std::string_view name) {
    Bytes b(1024, 0);
    std::memcpy(b.data(), name.data(), name.size());
    std::memcpy(b.data() + 100, "0000644", 7);
    std::memcpy(b.data() + 124, "00000000000", 11);
    std::memcpy(b.data() + 257, "ustar", 5);
    b[156] = '0';
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < 512; ++i)
        sum += (i >= 148 && i < 156) ? ' ' : b[i];
    char field[8];
    std::snprintf(field, sizeof field, "%06o", static_cast<unsigned>(sum));
    std::memcpy(b.data() + 148, field, 6);
    b[154] = 0;
    b[155] = ' ';
    return b;
}

inline std::vector<IdentifySample> identify_samples() {
    std::vector<IdentifySample> v;
    auto add = [&](std::string name, Bytes b, std::string key) {
        v.push_back({std::move(name), std::move(b), std::move(key)});
    };
    // images
    add("a.png", Bytes{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 0x0d, 'I',  'H',  'D',  'R', 0,
                       0,    0,   1,   0,   0,    0,    1,    8,    6, 0, 0, 0,    0x1f, 0x15, 0xc4, 0x89},
        "png");
    {
        Bytes j{0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0};
        add("a.jpg", j, "jpeg");
    }
    add("a.gif", Bytes{'G', 'I', 'F', '8', '9', 'a', 1, 0, 1, 0, 0, 0, 0}, "gif");
    {
        Bytes b(54, 0);
        b[0] = 'B', b[1] = 'M';
        put_le32(b, 2, 54);
        put_le32(b, 14, 40);
        add("a.bmp", b, "bmp");
    }
    {
        Bytes b(18 + 4 * 4 * 3, 0);
        b[2] = 2; // uncompressed true-color TGA
        put_le16(b, 12, 4);
        put_le16(b, 14, 4);
        b[16] = 24;
        add("a.tga", b, "tga");
    }
    add("a.tif", with_size(Bytes{'I', 'I', 42, 0, 8, 0, 0, 0}, 64), "tiff");
    add("a.webp", with_size(bytes_of(std::string_view("RIFF\x10\0\0\0WEBPVP8 ", 16)), 24), "webp");
    add("a.psd", with_size(Bytes{'8', 'B', 'P', 'S', 0, 1}, 32), "psd");
    add("a.svg", bytes_of("<?xml version=\"1.0\"?>\n<svg xmlns=\"http://www.w3.org/2000/svg\"></svg>\n"),
        "svg");
    // audio / video
    {
        Bytes b = bytes_of("RIFF");
        b.resize(44, 0);
        put_le32(b, 4, 36);
        std::memcpy(b.data() + 8, "WAVEfmt ", 8);
        put_le32(b, 16, 16);
        put_le16(b, 20, 1);
        add("a.wav", b, "wav");
    }
    add("a.flac", with_size(Bytes{'f', 'L', 'a', 'C', 0x80, 0, 0, 34}, 42), "flac");
    add("a.takx", with_size(Bytes{'T', 'K', 'X', '2', 2}, 34), "takx");
    add("a.ogg", with_size(bytes_of(std::string_view("OggS\0\x02", 6)), 64), "ogg");
    add("a.mp3", with_size(Bytes{'I', 'D', '3', 3, 0, 0, 0, 0, 0, 0}, 32), "mp3");
    add("a.mid", with_size(Bytes{'M', 'T', 'h', 'd', 0, 0, 0, 6, 0, 1}, 14), "midi");
    add("a.mp4", with_size(Bytes{0, 0, 0, 0x18, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm'}, 64), "mp4");
    add("a.mkv",
        with_size(
            Bytes{0x1a, 0x45, 0xdf, 0xa3, 0x9f, 0x42, 0x82, 0x88, 'm', 'a', 't', 'r', 'o', 's', 'k', 'a'},
            64),
        "mkv");
    // archives and compression
    add("a.zip", zip_with_first_member("readme.txt", "hello"), "zip");
    add("a.odt", zip_with_first_member("mimetype", "application/vnd.oasis.opendocument.text"), "odt");
    add("a.docx", zip_with_first_member("[Content_Types].xml", "<Types/>word/document.xml"), "docx");
    add("a.jar", zip_with_first_member("META-INF/MANIFEST.MF", "Manifest-Version: 1.0"), "jar");
    add("a.tar", tar_header("file.txt"), "tar");
    add("a.7z", with_size(Bytes{'7', 'z', 0xbc, 0xaf, 0x27, 0x1c, 0, 4}, 32), "7z");
    add("a.rar", with_size(Bytes{'R', 'a', 'r', '!', 0x1a, 0x07, 1, 0}, 16), "rar");
    add("a.gz", with_size(Bytes{0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3}, 20), "gzip");
    add("a.bz2", with_size(Bytes{'B', 'Z', 'h', '9', 0x31, 0x41, 0x59, 0x26, 0x53, 0x59}, 20), "bzip2");
    add("a.xz", with_size(Bytes{0xfd, '7', 'z', 'X', 'Z', 0, 0, 4, 0xe6, 0xd6, 0xb4, 0x46}, 32), "xz");
    add("a.zst", with_size(Bytes{0x28, 0xb5, 0x2f, 0xfd, 0x24, 0x05}, 16), "zstd");
    add("a.lz4", with_size(Bytes{0x04, 0x22, 0x4d, 0x18, 0x64, 0x40}, 16), "lz4");
    // executables
    {
        Bytes b(0x200, 0);
        b[0] = 'M', b[1] = 'Z';
        put_le32(b, 0x3c, 0x80);
        b[0x80] = 'P', b[0x81] = 'E';
        put_le16(b, 0x84, 0x8664);
        add("a.exe", b, "pe");
    }
    {
        Bytes b(0x480, 0);
        b[0] = 'M', b[1] = 'Z';
        add("dos.exe", b, "mz");
    }
    {
        Bytes b(64, 0);
        b[0] = 0x7f, b[1] = 'E', b[2] = 'L', b[3] = 'F', b[4] = 2, b[5] = 1, b[6] = 1;
        put_le16(b, 16, 3);
        put_le16(b, 18, 0x3e);
        add("liba.so", b, "elf");
    }
    {
        Bytes b(64, 0);
        put_le16(b, 0, 0x8664);
        put_le16(b, 2, 1);
        std::memcpy(b.data() + 20, ".text", 5);
        add("a.obj", b, "coff");
    }
    add("a.lib", with_size(bytes_of("!<arch>\n"), 68, ' '), "ar");
    add("a.class", with_size(Bytes{0xca, 0xfe, 0xba, 0xbe, 0, 0, 0, 52}, 16), "java-class");
    add("a.wasm", Bytes{0, 'a', 's', 'm', 1, 0, 0, 0}, "wasm");
    // documents, databases, scientific, firmware
    add("a.pdf", bytes_of("%PDF-1.7\n%\xe2\xe3\xcf\xd3\n1 0 obj\n"), "pdf");
    {
        Bytes b(512, 0);
        const std::uint8_t sig[] = {0xd0, 0xcf, 0x11, 0xe0, 0xa1, 0xb1, 0x1a, 0xe1};
        std::memcpy(b.data(), sig, 8);
        put_le16(b, 26, 3);
        put_le16(b, 28, 0xfffe);
        add("a.doc", b, "ole");
    }
    {
        Bytes b = with_size(bytes_of(std::string_view("SQLite format 3\0", 16)), 100);
        put_be16(b, 16, 4096);
        add("a.sqlite", b, "sqlite");
    }
    add("a.h5", with_size(Bytes{0x89, 'H', 'D', 'F', 0x0d, 0x0a, 0x1a, 0x0a}, 64), "hdf5");
    add("a.nc", with_size(Bytes{'C', 'D', 'F', 1}, 32), "netcdf");
    add("a.npy", with_size(bytes_of(std::string_view("\x93NUMPY\x01\x00", 8)), 64), "npy");
    add("a.fits", with_size(bytes_of("SIMPLE  =                    T / conforms to FITS standard"), 80, ' '),
        "fits");
    {
        Bytes b(64, 0);
        b[0] = 0xd0, b[1] = 0x0d, b[2] = 0xfe, b[3] = 0xed;
        b[7] = 64;
        add("a.dtb", b, "dtb");
    }
    add("a.woff2", with_size(bytes_of("wOF2"), 48), "woff2");
    add("a.hex", bytes_of(":10010000214601360121470136007EFE09D2190140\n:00000001FF\n"), "ihex");
    // text
    add("notes.txt", bytes_of("The quick brown fox jumps over the lazy dog.\nSecond line.\n"), "text");
    add("data.json", bytes_of("{\n  \"name\": \"value\",\n  \"n\": [1, 2, 3]\n}\n"), "json");
    add("doc.xml", bytes_of("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<root><item/></root>\n"), "xml");
    add("index.html", bytes_of("<!DOCTYPE html>\n<html><body>hi</body></html>\n"), "html");
    add("main.cpp", bytes_of("#include <cstdio>\nint main() { std::puts(\"hi\"); }\n"), "cpp");
    add("run.sh", bytes_of("#!/bin/sh\necho hi\n"), "shell");
    add("table.csv", bytes_of("a,b,c\n1,2,3\n4,5,6\n"), "csv");
    add("utf8.txt", bytes_of("na\xc3\xafve caf\xc3\xa9 \xe2\x82\xac 100\n"), "text");
    add("utf16.txt", Bytes{0xff, 0xfe, 'h', 0, 'i', 0, '\n', 0}, "text-utf16");
    add("a.rtf", bytes_of("{\\rtf1\\ansi Hello}\n"), "rtf");
    add("empty.dat", Bytes{}, "empty");
    return v;
}

} // namespace packer::fuzz
