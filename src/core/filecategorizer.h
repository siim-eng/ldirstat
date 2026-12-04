#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

#include "direntrystore.h"

namespace ldirstat {

enum class FileCategory : uint16_t {
    Unknown = 0,
    Archive,
    Compressed,
    Database,
    DiskImage,
    Document,
    Package,
    Image,
    BackupTemp,
    Cache,
    Library,
    Log,
    Music,
    ObjectGenerated,
    Source,
    Video,
    Executable,
};

enum class FileType : uint16_t {
    Unknown = 0,
    Executable,
    Cache,
    Ext3gp,
    Ext7z,
    ExtA,
    ExtAac,
    ExtAiff,
    ExtApk,
    ExtAppImage,
    ExtArw,
    ExtAvi,
    ExtAvif,
    ExtBak,
    ExtBmp,
    ExtBz2,
    ExtC,
    ExtCPlusPlus,
    ExtCab,
    ExtCc,
    ExtClass,
    ExtCommitMeta,
    ExtConf,
    ExtCp,
    ExtCpio,
    ExtCpp,
    ExtCr2,
    ExtCrdownload,
    ExtCs,
    ExtCss,
    ExtCsv,
    ExtCxx,
    ExtDb,
    ExtDb3,
    ExtDeb,
    ExtDesktop,
    ExtDll,
    ExtDng,
    ExtDoc,
    ExtDocx,
    ExtDylib,
    ExtEpub,
    ExtErr,
    ExtFile,
    ExtFlac,
    ExtFlatpak,
    ExtFlv,
    ExtFrm,
    ExtGif,
    ExtGo,
    ExtGz,
    ExtH,
    ExtHeic,
    ExtHh,
    ExtHp,
    ExtHpp,
    ExtHtml,
    ExtHxx,
    ExtI,
    ExtIbd,
    ExtIco,
    ExtIni,
    ExtIso,
    ExtJava,
    ExtJournal,
    ExtJournalTilde,
    ExtJpeg,
    ExtJpg,
    ExtJs,
    ExtJson,
    ExtJsx,
    ExtJxl,
    ExtKo,
    ExtKt,
    ExtKts,
    ExtLog,
    ExtLz,
    ExtLz4,
    ExtLzma,
    ExtM2ts,
    ExtM4a,
    ExtM4v,
    ExtMd,
    ExtMdb,
    ExtMid,
    ExtMkv,
    ExtMm,
    ExtMov,
    ExtMp3,
    ExtMp4,
    ExtMpeg,
    ExtMpg,
    ExtMyd,
    ExtMyi,
    ExtNef,
    ExtO,
    ExtObj,
    ExtOdg,
    ExtOdp,
    ExtOds,
    ExtOdt,
    ExtOga,
    ExtOgg,
    ExtOgv,
    ExtOld,
    ExtOpus,
    ExtOut,
    ExtPart,
    ExtPdf,
    ExtPid,
    ExtPl,
    ExtPng,
    ExtPpt,
    ExtPptx,
    ExtPs,
    ExtPsd,
    ExtPyc,
    ExtPy,
    ExtQcow2,
    ExtRar,
    ExtRb,
    ExtRpm,
    ExtRs,
    ExtRtf,
    ExtS,
    ExtScss,
    ExtService,
    ExtSh,
    ExtSnap,
    ExtSo,
    ExtSql,
    ExtSqlite,
    ExtSqlite3,
    ExtSvg,
    ExtSwp,
    ExtTar,
    ExtTbz2,
    ExtTgz,
    ExtTif,
    ExtTiff,
    ExtTmp,
    ExtToml,
    ExtTs,
    ExtTsx,
    ExtTxt,
    ExtTxz,
    ExtTzst,
    ExtUi,
    ExtVmdk,
    ExtVob,
    ExtWasm,
    ExtWav,
    ExtWebm,
    ExtWebp,
    ExtWma,
    ExtWmv,
    ExtWoff2,
    ExtXcf,
    ExtXls,
    ExtXlsx,
    ExtXlsm,
    ExtXml,
    ExtXz,
    ExtYaml,
    ExtYml,
    ExtZip,
    ExtZst,
    ExtZstd,
    VersionedSharedLibrary,
};

class FileCategorizer final {
public:
    struct FileTypeSpec {
        FileType type = FileType::Unknown;
        std::string_view extension;
        FileCategory category = FileCategory::Unknown;
        const char *displayName = nullptr;
    };

    static constexpr size_t kCategoryCount = static_cast<size_t>(FileCategory::Executable) + 1;
    static constexpr size_t kTypeCount = static_cast<size_t>(FileType::VersionedSharedLibrary) + 1;

    static constexpr size_t categoryIndex(FileCategory category) { return static_cast<size_t>(category); }
    static constexpr size_t typeIndex(FileType type) { return static_cast<size_t>(type); }

    static constexpr const char *categoryName(FileCategory category) {
        switch (category) {
        case FileCategory::Unknown: return "unknown";
        case FileCategory::Archive: return "archive";
        case FileCategory::Compressed: return "compressed";
        case FileCategory::Database: return "database";
        case FileCategory::DiskImage: return "disk_image";
        case FileCategory::Document: return "document";
        case FileCategory::Package: return "package";
        case FileCategory::Image: return "image";
        case FileCategory::BackupTemp: return "backup_temp";
        case FileCategory::Cache: return "cache";
        case FileCategory::Library: return "library";
        case FileCategory::Log: return "log";
        case FileCategory::Music: return "music";
        case FileCategory::ObjectGenerated: return "object_generated";
        case FileCategory::Source: return "source";
        case FileCategory::Video: return "video";
        case FileCategory::Executable: return "executable";
        }

        return "unknown";
    }

    static constexpr const char *displayCategoryName(FileCategory category) {
        switch (category) {
        case FileCategory::Unknown: return "Unknown";
        case FileCategory::Archive: return "Archive";
        case FileCategory::Compressed: return "Compressed";
        case FileCategory::Database: return "Database";
        case FileCategory::DiskImage: return "Disk image";
        case FileCategory::Document: return "Document";
        case FileCategory::Package: return "Package";
        case FileCategory::Image: return "Image";
        case FileCategory::BackupTemp: return "Backup/temp";
        case FileCategory::Cache: return "Cache";
        case FileCategory::Library: return "Library";
        case FileCategory::Log: return "Log";
        case FileCategory::Music: return "Music";
        case FileCategory::ObjectGenerated: return "Object/generated";
        case FileCategory::Source: return "Source";
        case FileCategory::Video: return "Video";
        case FileCategory::Executable: return "Executable";
        }

        return "Unknown";
    }

    static inline FileCategory categoryForType(FileType type) {
        const size_t index = typeIndex(type);
        if (index >= kTypeCategories.size()) return FileCategory::Unknown;
        return kTypeCategories[index];
    }

    static inline std::string_view extensionForType(FileType type) {
        if (type == FileType::Unknown) return {};
        if (type == FileType::Executable) return {};
        if (type == FileType::Cache) return {};
        if (type == FileType::VersionedSharedLibrary) return {};

        const size_t index = typeIndex(type);
        if (index >= kTypeExtensions.size()) return {};
        return kTypeExtensions[index];
    }

    static inline const char *displayNameForType(FileType type) {
        if (type == FileType::Unknown) return "Unknown";
        if (type == FileType::Executable) return "Executable";
        if (type == FileType::Cache) return "Cache file";
        if (type == FileType::VersionedSharedLibrary) return "Versioned shared library";

        const size_t index = typeIndex(type);
        if (index >= kTypeDisplayNames.size()) return nullptr;
        return kTypeDisplayNames[index];
    }

    static inline FileType categorize(std::string_view utf8Path) {
        const BasenameView base = findBasename(utf8Path);
        const ExtensionView ext = findExtension(base);
        return categorizeResolved(base, ext);
    }

    struct Result {
        FileType type;
        const char *extensionPtr;
        size_t extensionLen;
    };

    static inline Result categorizeWithExtension(std::string_view utf8Path) {
        const BasenameView base = findBasename(utf8Path);
        const ExtensionView ext = findExtension(base);
        return {categorizeResolved(base, ext), ext.ptr, ext.len};
    }

private:
    struct BasenameView {
        const char *ptr;
        size_t len;
    };

    struct ExtensionView {
        const char *ptr;
        size_t len;
    };

    // Metadata source of truth for extension/category/display metadata.
    // Some FileType values intentionally have multiple extensions (for example
    // executable formats), so the per-type builders keep the first display
    // extension/name they encounter.
    // The hot-path extension matcher stays hand-written below to keep scanning fast.
    static constexpr auto kExtensionTypes = std::to_array<FileTypeSpec>({
        {FileType::Ext3gp, "3gp", FileCategory::Video, "3GP video"},
        {FileType::Ext7z, "7z", FileCategory::Archive, "7-Zip archive"},
        {FileType::ExtA, "a", FileCategory::Library, "Static library"},
        {FileType::ExtAac, "aac", FileCategory::Music, "AAC audio"},
        {FileType::ExtAiff, "aiff", FileCategory::Music, "AIFF audio"},
        {FileType::ExtApk, "apk", FileCategory::Package, "Android package"},
        {FileType::ExtAppImage, "appimage", FileCategory::Package, "AppImage package"},
        {FileType::ExtArw, "arw", FileCategory::Image, "Sony raw photo"},
        {FileType::ExtAvi, "avi", FileCategory::Video, "AVI video"},
        {FileType::ExtAvif, "avif", FileCategory::Image, "AVIF image"},
        {FileType::ExtBak, "bak", FileCategory::BackupTemp, "Backup file"},
        {FileType::ExtBmp, "bmp", FileCategory::Image, "Bitmap image"},
        {FileType::ExtBz2, "bz2", FileCategory::Compressed, "Bzip2 compressed"},
        {FileType::ExtC, "c", FileCategory::Source, "C source"},
        {FileType::ExtCPlusPlus, "c++", FileCategory::Source, "C++ source"},
        {FileType::ExtCab, "cab", FileCategory::Archive, "Cabinet archive"},
        {FileType::ExtCc, "cc", FileCategory::Source, "C++ source"},
        {FileType::ExtClass, "class", FileCategory::ObjectGenerated, "Java class"},
        {FileType::ExtCommitMeta, "commitmeta", FileCategory::ObjectGenerated, "Commit metadata"},
        {FileType::ExtConf, "conf", FileCategory::Document, "Configuration file"},
        {FileType::ExtCp, "cp", FileCategory::Source, "C++ source"},
        {FileType::ExtCpio, "cpio", FileCategory::Archive, "CPIO archive"},
        {FileType::ExtCpp, "cpp", FileCategory::Source, "C++ source"},
        {FileType::ExtCr2, "cr2", FileCategory::Image, "Canon raw photo"},
        {FileType::ExtCrdownload, "crdownload", FileCategory::BackupTemp, "Chrome partial download"},
        {FileType::ExtCs, "cs", FileCategory::Source, "C# source"},
        {FileType::ExtCss, "css", FileCategory::Source, "CSS stylesheet"},
        {FileType::ExtCsv, "csv", FileCategory::Document, "CSV spreadsheet"},
        {FileType::ExtCxx, "cxx", FileCategory::Source, "C++ source"},
        {FileType::ExtDb, "db", FileCategory::Database, "Database file"},
        {FileType::ExtDb3, "db3", FileCategory::Database, "SQLite database"},
        {FileType::ExtDeb, "deb", FileCategory::Package, "Debian package"},
        {FileType::ExtDesktop, "desktop", FileCategory::Document, "Desktop entry"},
        {FileType::ExtDll, "dll", FileCategory::Library, "Dynamic-link library"},
        {FileType::ExtDng, "dng", FileCategory::Image, "DNG raw photo"},
        {FileType::ExtDoc, "doc", FileCategory::Document, "Legacy Word document"},
        {FileType::ExtDocx, "docx", FileCategory::Document, "Word document"},
        {FileType::ExtDylib, "dylib", FileCategory::Library, "macOS dynamic library"},
        {FileType::Executable, "elf", FileCategory::Executable, "ELF executable"},
        {FileType::ExtEpub, "epub", FileCategory::Document, "EPUB e-book"},
        {FileType::ExtErr, "err", FileCategory::Log, "Error log"},
        {FileType::Executable, "exe", FileCategory::Executable, "Windows executable"},
        {FileType::ExtFile, "file", FileCategory::ObjectGenerated, "Generated file"},
        {FileType::ExtFlac, "flac", FileCategory::Music, "FLAC lossless audio"},
        {FileType::ExtFlatpak, "flatpak", FileCategory::Package, "Flatpak package"},
        {FileType::ExtFlv, "flv", FileCategory::Video, "Flash video"},
        {FileType::ExtFrm, "frm", FileCategory::Database, "MySQL table definition"},
        {FileType::ExtGif, "gif", FileCategory::Image, "GIF image"},
        {FileType::ExtGo, "go", FileCategory::Source, "Go source"},
        {FileType::ExtGz, "gz", FileCategory::Compressed, "Gzip compressed"},
        {FileType::ExtH, "h", FileCategory::Source, "C/C++ header"},
        {FileType::ExtHeic, "heic", FileCategory::Image, "HEIC image"},
        {FileType::ExtHh, "hh", FileCategory::Source, "C++ header"},
        {FileType::ExtHp, "hp", FileCategory::Source, "C++ header"},
        {FileType::ExtHpp, "hpp", FileCategory::Source, "C++ header"},
        {FileType::ExtHtml, "html", FileCategory::Document, "HTML document"},
        {FileType::ExtHxx, "hxx", FileCategory::Source, "C++ header"},
        {FileType::ExtI, "i", FileCategory::Source, "Preprocessed source"},
        {FileType::ExtIbd, "ibd", FileCategory::Database, "InnoDB tablespace"},
        {FileType::ExtIco, "ico", FileCategory::Image, "Icon image"},
        {FileType::ExtIni, "ini", FileCategory::Document, "INI configuration"},
        {FileType::ExtIso, "iso", FileCategory::DiskImage, "ISO disk image"},
        {FileType::ExtJava, "java", FileCategory::Source, "Java source"},
        {FileType::ExtJournal, "journal", FileCategory::Log, "Journal log"},
        {FileType::ExtJournalTilde, "journal~", FileCategory::Log, "Journal log backup"},
        {FileType::ExtJpeg, "jpeg", FileCategory::Image, "JPEG image"},
        {FileType::ExtJpg, "jpg", FileCategory::Image, "JPEG image"},
        {FileType::ExtJs, "js", FileCategory::Source, "JavaScript source"},
        {FileType::ExtJson, "json", FileCategory::Document, "JSON document"},
        {FileType::ExtJsx, "jsx", FileCategory::Source, "React JSX source"},
        {FileType::ExtJxl, "jxl", FileCategory::Image, "JPEG XL image"},
        {FileType::ExtKo, "ko", FileCategory::ObjectGenerated, "Kernel module"},
        {FileType::ExtKt, "kt", FileCategory::Source, "Kotlin source"},
        {FileType::ExtKts, "kts", FileCategory::Source, "Kotlin script"},
        {FileType::ExtLog, "log", FileCategory::Log, "Log file"},
        {FileType::ExtLz, "lz", FileCategory::Compressed, "Lzip compressed"},
        {FileType::ExtLz4, "lz4", FileCategory::Compressed, "LZ4 compressed"},
        {FileType::ExtLzma, "lzma", FileCategory::Compressed, "LZMA compressed"},
        {FileType::ExtM2ts, "m2ts", FileCategory::Video, "MPEG-2 transport stream video"},
        {FileType::ExtM4a, "m4a", FileCategory::Music, "MPEG-4 audio"},
        {FileType::ExtM4v, "m4v", FileCategory::Video, "MPEG-4 video"},
        {FileType::ExtMd, "md", FileCategory::Document, "Markdown document"},
        {FileType::ExtMdb, "mdb", FileCategory::Database, "Access database"},
        {FileType::ExtMid, "mid", FileCategory::Music, "MIDI audio"},
        {FileType::ExtMkv, "mkv", FileCategory::Video, "Matroska video"},
        {FileType::ExtMm, "mm", FileCategory::Source, "Objective-C++ source"},
        {FileType::ExtMov, "mov", FileCategory::Video, "QuickTime video"},
        {FileType::ExtMp3, "mp3", FileCategory::Music, "MP3 audio"},
        {FileType::ExtMp4, "mp4", FileCategory::Video, "MPEG-4 video"},
        {FileType::ExtMpeg, "mpeg", FileCategory::Video, "MPEG video"},
        {FileType::ExtMpg, "mpg", FileCategory::Video, "MPEG video"},
        {FileType::ExtMyd, "myd", FileCategory::Database, "MyISAM data"},
        {FileType::ExtMyi, "myi", FileCategory::Database, "MyISAM index"},
        {FileType::ExtNef, "nef", FileCategory::Image, "Nikon raw photo"},
        {FileType::ExtO, "o", FileCategory::ObjectGenerated, "Object file"},
        {FileType::ExtObj, "obj", FileCategory::ObjectGenerated, "Object file"},
        {FileType::ExtOdg, "odg", FileCategory::Document, "ODG drawing"},
        {FileType::ExtOdp, "odp", FileCategory::Document, "ODP presentation"},
        {FileType::ExtOds, "ods", FileCategory::Document, "ODS spreadsheet"},
        {FileType::ExtOdt, "odt", FileCategory::Document, "ODT document"},
        {FileType::ExtOga, "oga", FileCategory::Music, "Ogg audio"},
        {FileType::ExtOgg, "ogg", FileCategory::Music, "Ogg Vorbis audio"},
        {FileType::ExtOgv, "ogv", FileCategory::Video, "Ogg video"},
        {FileType::ExtOld, "old", FileCategory::BackupTemp, "Old backup"},
        {FileType::ExtOpus, "opus", FileCategory::Music, "Opus audio"},
        {FileType::ExtOut, "out", FileCategory::Log, "Output log"},
        {FileType::ExtPart, "part", FileCategory::BackupTemp, "Partial download"},
        {FileType::ExtPdf, "pdf", FileCategory::Document, "PDF document"},
        {FileType::ExtPid, "pid", FileCategory::Log, "Process ID file"},
        {FileType::ExtPl, "pl", FileCategory::Source, "Perl source"},
        {FileType::ExtPng, "png", FileCategory::Image, "PNG image"},
        {FileType::ExtPpt, "ppt", FileCategory::Document, "Legacy PowerPoint presentation"},
        {FileType::ExtPptx, "pptx", FileCategory::Document, "PowerPoint presentation"},
        {FileType::ExtPs, "ps", FileCategory::Document, "PostScript document"},
        {FileType::ExtPsd, "psd", FileCategory::Image, "Photoshop image"},
        {FileType::ExtPyc, "pyc", FileCategory::ObjectGenerated, "Python bytecode"},
        {FileType::ExtPy, "py", FileCategory::Source, "Python source"},
        {FileType::ExtQcow2, "qcow2", FileCategory::DiskImage, "QEMU disk image"},
        {FileType::ExtRar, "rar", FileCategory::Archive, "RAR archive"},
        {FileType::ExtRb, "rb", FileCategory::Source, "Ruby source"},
        {FileType::ExtRpm, "rpm", FileCategory::Package, "RPM package"},
        {FileType::ExtRs, "rs", FileCategory::Source, "Rust source"},
        {FileType::ExtRtf, "rtf", FileCategory::Document, "Rich text document"},
        {FileType::ExtS, "s", FileCategory::Source, "Assembly source"},
        {FileType::ExtScss, "scss", FileCategory::Source, "SCSS stylesheet"},
        {FileType::ExtService, "service", FileCategory::Document, "Systemd service unit"},
        {FileType::ExtSh, "sh", FileCategory::Source, "Shell script"},
        {FileType::ExtSnap, "snap", FileCategory::Package, "Snap package"},
        {FileType::ExtSo, "so", FileCategory::Library, "Shared library"},
        {FileType::ExtSql, "sql", FileCategory::Source, "SQL source"},
        {FileType::ExtSqlite, "sqlite", FileCategory::Database, "SQLite database"},
        {FileType::ExtSqlite3, "sqlite3", FileCategory::Database, "SQLite database"},
        {FileType::ExtSvg, "svg", FileCategory::Image, "SVG vector image"},
        {FileType::ExtSwp, "swp", FileCategory::BackupTemp, "Vim swap file"},
        {FileType::ExtTar, "tar", FileCategory::Archive, "Tar archive"},
        {FileType::ExtTbz2, "tbz2", FileCategory::Archive, "Tar+bzip2 archive"},
        {FileType::ExtTgz, "tgz", FileCategory::Archive, "Tar+gzip archive"},
        {FileType::ExtTif, "tif", FileCategory::Image, "TIFF image"},
        {FileType::ExtTiff, "tiff", FileCategory::Image, "TIFF image"},
        {FileType::ExtTmp, "tmp", FileCategory::BackupTemp, "Temporary file"},
        {FileType::ExtToml, "toml", FileCategory::Document, "TOML document"},
        {FileType::ExtTs, "ts", FileCategory::Source, "TypeScript source"},
        {FileType::ExtTsx, "tsx", FileCategory::Source, "React TSX source"},
        {FileType::ExtTxt, "txt", FileCategory::Document, "Text file"},
        {FileType::ExtTxz, "txz", FileCategory::Archive, "Tar+xz archive"},
        {FileType::ExtTzst, "tzst", FileCategory::Archive, "Tar+zstd archive"},
        {FileType::ExtUi, "ui", FileCategory::Source, "Qt UI form"},
        {FileType::ExtVmdk, "vmdk", FileCategory::DiskImage, "VMware disk image"},
        {FileType::ExtVob, "vob", FileCategory::Video, "DVD video"},
        {FileType::ExtWasm, "wasm", FileCategory::ObjectGenerated, "WebAssembly binary"},
        {FileType::ExtWav, "wav", FileCategory::Music, "WAV audio"},
        {FileType::ExtWebm, "webm", FileCategory::Video, "WebM video"},
        {FileType::ExtWebp, "webp", FileCategory::Image, "WebP image"},
        {FileType::ExtWma, "wma", FileCategory::Music, "WMA audio"},
        {FileType::ExtWmv, "wmv", FileCategory::Video, "WMV video"},
        {FileType::ExtWoff2, "woff2", FileCategory::ObjectGenerated, "WOFF2 web font"},
        {FileType::ExtXcf, "xcf", FileCategory::Image, "GIMP image"},
        {FileType::ExtXls, "xls", FileCategory::Document, "Legacy Excel spreadsheet"},
        {FileType::ExtXlsx, "xlsx", FileCategory::Document, "Excel spreadsheet"},
        {FileType::ExtXlsm, "xlsm", FileCategory::Document, "Excel macro spreadsheet"},
        {FileType::ExtXml, "xml", FileCategory::Document, "XML document"},
        {FileType::ExtXz, "xz", FileCategory::Compressed, "XZ compressed"},
        {FileType::ExtYaml, "yaml", FileCategory::Document, "YAML document"},
        {FileType::ExtYml, "yml", FileCategory::Document, "YAML document"},
        {FileType::ExtZip, "zip", FileCategory::Archive, "ZIP archive"},
        {FileType::ExtZst, "zst", FileCategory::Compressed, "Zstandard compressed"},
        {FileType::ExtZstd, "zstd", FileCategory::Compressed, "Zstandard compressed"},
    });

    // Used by the out-of-class constant definitions at the end of this file.
    // cppcheck-suppress unusedPrivateFunction
    static constexpr std::array<FileCategory, kTypeCount> buildTypeCategories() {
        std::array<FileCategory, kTypeCount> categories{};
        categories[typeIndex(FileType::Executable)] = FileCategory::Executable;
        categories[typeIndex(FileType::Cache)] = FileCategory::Cache;
        categories[typeIndex(FileType::VersionedSharedLibrary)] = FileCategory::Library;

        for (const FileTypeSpec &spec : kExtensionTypes)
            categories[typeIndex(spec.type)] = spec.category;

        return categories;
    }

    // cppcheck-suppress unusedPrivateFunction
    static constexpr std::array<std::string_view, kTypeCount> buildTypeExtensions() {
        std::array<std::string_view, kTypeCount> extensions{};

        for (const FileTypeSpec &spec : kExtensionTypes) {
            const size_t index = typeIndex(spec.type);
            if (extensions[index].empty()) extensions[index] = spec.extension;
        }

        return extensions;
    }

    // cppcheck-suppress unusedPrivateFunction
    static constexpr std::array<const char *, kTypeCount> buildTypeDisplayNames() {
        std::array<const char *, kTypeCount> names{};

        for (const FileTypeSpec &spec : kExtensionTypes) {
            const size_t index = typeIndex(spec.type);
            if (names[index] == nullptr) names[index] = spec.displayName;
        }

        return names;
    }

    static const std::array<FileCategory, kTypeCount> kTypeCategories;
    static const std::array<std::string_view, kTypeCount> kTypeExtensions;
    static const std::array<const char *, kTypeCount> kTypeDisplayNames;

    static inline bool isSlash(char c) { return c == '/'; }

    static inline char asciiLower(char c) {
        const unsigned char uc = static_cast<unsigned char>(c);
        return (uc >= 'A' && uc <= 'Z') ? static_cast<char>(uc | 0x20u) : c;
    }

    static constexpr uint64_t lowerMaskForLen(size_t len) {
        uint64_t mask = 0;
        for (size_t i = 0; i < len; ++i)
            mask |= (uint64_t{0x20} << (i * 8));
        return mask;
    }

    static constexpr uint64_t packLiteral(const char *s, size_t len) {
        uint64_t value = 0;
        for (size_t i = 0; i < len; ++i) {
            auto c = static_cast<unsigned char>(s[i]);
            if (c >= 'A' && c <= 'Z') c |= 0x20;
            value |= static_cast<uint64_t>(c) << (i * 8);
        }
        return value;
    }

    template<size_t N> static constexpr uint64_t lit(const char (&s)[N]) {
        static_assert(N >= 2, "literal must not be empty");
        static_assert(N - 1 <= 8, "only supports up to 8 chars");
        return packLiteral(s, N - 1);
    }

    template<size_t N> static inline bool equalsLiteralIgnoreCase(const char *s, size_t len, const char (&literal)[N]) {
        static_assert(N >= 2, "literal must not be empty");
        if (len != N - 1) return false;

        for (size_t i = 0; i < len; ++i) {
            if (asciiLower(s[i]) != literal[i]) return false;
        }

        return true;
    }

    static inline uint64_t loadLowerAsciiUpTo8(const char *s, size_t len) {
        uint64_t value = 0;
        std::memcpy(&value, s, len);
        value |= lowerMaskForLen(len);
        return value;
    }

    static inline BasenameView findBasename(std::string_view path) {
        const char *s = path.data();
        size_t end = path.size();

        while (end > 0 && isSlash(s[end - 1]))
            --end;
        if (end == 0) return {nullptr, 0};

        size_t base = end;
        while (base > 0 && !isSlash(s[base - 1]))
            --base;

        return {s + base, end - base};
    }

    static inline ExtensionView findExtension(BasenameView base) {
        if (base.ptr == nullptr || base.len == 0) return {nullptr, 0};

        const char *s = base.ptr;
        const size_t end = base.len;

        for (size_t i = end; i > 0; --i) {
            if (s[i - 1] != '.') continue;

            const size_t dot = i - 1;
            if (dot == 0) return {nullptr, 0};

            const size_t extLen = end - (dot + 1);
            if (extLen == 0 || extLen > 10) return {nullptr, 0};

            return {s + dot + 1, extLen};
        }

        return {nullptr, 0};
    }

    static inline FileType categorizeCaseSensitive(BasenameView base) {
        if (base.ptr == nullptr || base.len < 7) return FileType::Unknown;

        const char *s = base.ptr;
        if (s[0] != 'l' || s[1] != 'i' || s[2] != 'b') return FileType::Unknown;

        for (size_t i = 3; i + 3 < base.len; ++i) {
            if (s[i] == '.' && s[i + 1] == 's' && s[i + 2] == 'o' && s[i + 3] == '.') return FileType::VersionedSharedLibrary;
        }

        return FileType::Unknown;
    }

    static inline FileType categorizeResolved(BasenameView base, ExtensionView ext) {
        if (ext.ptr != nullptr) {
            const FileType type = categorizeExtension(ext.ptr, ext.len);
            if (type != FileType::Unknown) return type;
        }

        return categorizeCaseSensitive(base);
    }

    static inline FileType categorizeExtension(const char *ext, size_t len) {
        if (len == 0 || len > 10) return FileType::Unknown;

        const char c0 = asciiLower(ext[0]);

        if (len <= 8) {
            const uint64_t v = loadLowerAsciiUpTo8(ext, len);

            switch (len) {
            case 1: return categorizeLen1(v, c0);
            case 2: return categorizeLen2(v, c0);
            case 3: return categorizeLen3(v, c0);
            case 4: return categorizeLen4(v, c0);
            case 5: return categorizeLen5(v, c0);
            case 6: return categorizeLen6(v, c0);
            case 7: return categorizeLen7(v, c0);
            case 8: return categorizeLen8(v, c0);
            default: return FileType::Unknown;
            }
        }

        switch (len) {
        case 10: return categorizeLen10(ext, len, c0);
        default: return FileType::Unknown;
        }
    }

    static inline FileType categorizeLen1(uint64_t v, char c0) {
        switch (c0) {
        case 'a':
            if (v == lit("a")) return FileType::ExtA;
            break;
        case 'c':
            if (v == lit("c")) return FileType::ExtC;
            break;
        case 'h':
            if (v == lit("h")) return FileType::ExtH;
            break;
        case 'i':
            if (v == lit("i")) return FileType::ExtI;
            break;
        case 'o':
            if (v == lit("o")) return FileType::ExtO;
            break;
        case 's':
            if (v == lit("s")) return FileType::ExtS;
            break;
        default: break;
        }

        return FileType::Unknown;
    }

    static inline FileType categorizeLen2(uint64_t v, char c0) {
        switch (c0) {
        case '7':
            if (v == lit("7z")) return FileType::Ext7z;
            break;
        case 'c':
            if (v == lit("cc")) return FileType::ExtCc;
            if (v == lit("cp")) return FileType::ExtCp;
            if (v == lit("cs")) return FileType::ExtCs;
            break;
        case 'd':
            if (v == lit("db")) return FileType::ExtDb;
            break;
        case 'g':
            if (v == lit("go")) return FileType::ExtGo;
            if (v == lit("gz")) return FileType::ExtGz;
            break;
        case 'h':
            if (v == lit("hh")) return FileType::ExtHh;
            if (v == lit("hp")) return FileType::ExtHp;
            break;
        case 'j':
            if (v == lit("js")) return FileType::ExtJs;
            break;
        case 'k':
            if (v == lit("ko")) return FileType::ExtKo;
            if (v == lit("kt")) return FileType::ExtKt;
            break;
        case 'l':
            if (v == lit("lz")) return FileType::ExtLz;
            break;
        case 'm':
            if (v == lit("md")) return FileType::ExtMd;
            if (v == lit("mm")) return FileType::ExtMm;
            break;
        case 'p':
            if (v == lit("pl")) return FileType::ExtPl;
            if (v == lit("ps")) return FileType::ExtPs;
            if (v == lit("py")) return FileType::ExtPy;
            break;
        case 'r':
            if (v == lit("rb")) return FileType::ExtRb;
            if (v == lit("rs")) return FileType::ExtRs;
            break;
        case 's':
            if (v == lit("sh")) return FileType::ExtSh;
            if (v == lit("so")) return FileType::ExtSo;
            break;
        case 't':
            if (v == lit("ts")) return FileType::ExtTs;
            break;
        case 'u':
            if (v == lit("ui")) return FileType::ExtUi;
            break;
        case 'x':
            if (v == lit("xz")) return FileType::ExtXz;
            break;
        default: break;
        }

        return FileType::Unknown;
    }

    static inline FileType categorizeLen3(uint64_t v, char c0) {
        switch (c0) {
        case '3':
            if (v == lit("3gp")) return FileType::Ext3gp;
            break;
        case 'a':
            if (v == lit("aac")) return FileType::ExtAac;
            if (v == lit("apk")) return FileType::ExtApk;
            if (v == lit("arw")) return FileType::ExtArw;
            if (v == lit("avi")) return FileType::ExtAvi;
            break;
        case 'b':
            if (v == lit("bak")) return FileType::ExtBak;
            if (v == lit("bmp")) return FileType::ExtBmp;
            if (v == lit("bz2")) return FileType::ExtBz2;
            break;
        case 'c':
            if (v == lit("c++")) return FileType::ExtCPlusPlus;
            if (v == lit("cab")) return FileType::ExtCab;
            if (v == lit("cpp")) return FileType::ExtCpp;
            if (v == lit("cr2")) return FileType::ExtCr2;
            if (v == lit("css")) return FileType::ExtCss;
            if (v == lit("csv")) return FileType::ExtCsv;
            if (v == lit("cxx")) return FileType::ExtCxx;
            break;
        case 'd':
            if (v == lit("db3")) return FileType::ExtDb3;
            if (v == lit("deb")) return FileType::ExtDeb;
            if (v == lit("dll")) return FileType::ExtDll;
            if (v == lit("dng")) return FileType::ExtDng;
            if (v == lit("doc")) return FileType::ExtDoc;
            break;
        case 'e':
            if (v == lit("elf")) return FileType::Executable;
            if (v == lit("err")) return FileType::ExtErr;
            if (v == lit("exe")) return FileType::Executable;
            break;
        case 'f':
            if (v == lit("frm")) return FileType::ExtFrm;
            if (v == lit("flv")) return FileType::ExtFlv;
            break;
        case 'g':
            if (v == lit("gif")) return FileType::ExtGif;
            break;
        case 'h':
            if (v == lit("hpp")) return FileType::ExtHpp;
            if (v == lit("hxx")) return FileType::ExtHxx;
            break;
        case 'i':
            if (v == lit("ibd")) return FileType::ExtIbd;
            if (v == lit("ico")) return FileType::ExtIco;
            if (v == lit("ini")) return FileType::ExtIni;
            if (v == lit("iso")) return FileType::ExtIso;
            break;
        case 'j':
            if (v == lit("jpg")) return FileType::ExtJpg;
            if (v == lit("jsx")) return FileType::ExtJsx;
            if (v == lit("jxl")) return FileType::ExtJxl;
            break;
        case 'k':
            if (v == lit("kts")) return FileType::ExtKts;
            break;
        case 'l':
            if (v == lit("lz4")) return FileType::ExtLz4;
            if (v == lit("log")) return FileType::ExtLog;
            break;
        case 'm':
            if (v == lit("m4a")) return FileType::ExtM4a;
            if (v == lit("m4v")) return FileType::ExtM4v;
            if (v == lit("mdb")) return FileType::ExtMdb;
            if (v == lit("mid")) return FileType::ExtMid;
            if (v == lit("mkv")) return FileType::ExtMkv;
            if (v == lit("mov")) return FileType::ExtMov;
            if (v == lit("mp3")) return FileType::ExtMp3;
            if (v == lit("mp4")) return FileType::ExtMp4;
            if (v == lit("mpg")) return FileType::ExtMpg;
            if (v == lit("myd")) return FileType::ExtMyd;
            if (v == lit("myi")) return FileType::ExtMyi;
            break;
        case 'n':
            if (v == lit("nef")) return FileType::ExtNef;
            break;
        case 'o':
            if (v == lit("obj")) return FileType::ExtObj;
            if (v == lit("odg")) return FileType::ExtOdg;
            if (v == lit("odp")) return FileType::ExtOdp;
            if (v == lit("ods")) return FileType::ExtOds;
            if (v == lit("odt")) return FileType::ExtOdt;
            if (v == lit("oga")) return FileType::ExtOga;
            if (v == lit("ogg")) return FileType::ExtOgg;
            if (v == lit("ogv")) return FileType::ExtOgv;
            if (v == lit("old")) return FileType::ExtOld;
            if (v == lit("out")) return FileType::ExtOut;
            break;
        case 'p':
            if (v == lit("pdf")) return FileType::ExtPdf;
            if (v == lit("pid")) return FileType::ExtPid;
            if (v == lit("png")) return FileType::ExtPng;
            if (v == lit("ppt")) return FileType::ExtPpt;
            if (v == lit("psd")) return FileType::ExtPsd;
            if (v == lit("pyc")) return FileType::ExtPyc;
            break;
        case 'r':
            if (v == lit("rar")) return FileType::ExtRar;
            if (v == lit("rpm")) return FileType::ExtRpm;
            if (v == lit("rtf")) return FileType::ExtRtf;
            break;
        case 's':
            if (v == lit("sql")) return FileType::ExtSql;
            if (v == lit("svg")) return FileType::ExtSvg;
            if (v == lit("swp")) return FileType::ExtSwp;
            break;
        case 't':
            if (v == lit("tar")) return FileType::ExtTar;
            if (v == lit("tgz")) return FileType::ExtTgz;
            if (v == lit("tif")) return FileType::ExtTif;
            if (v == lit("tmp")) return FileType::ExtTmp;
            if (v == lit("tsx")) return FileType::ExtTsx;
            if (v == lit("txt")) return FileType::ExtTxt;
            if (v == lit("txz")) return FileType::ExtTxz;
            break;
        case 'v':
            if (v == lit("vob")) return FileType::ExtVob;
            break;
        case 'w':
            if (v == lit("wav")) return FileType::ExtWav;
            if (v == lit("wma")) return FileType::ExtWma;
            if (v == lit("wmv")) return FileType::ExtWmv;
            break;
        case 'x':
            if (v == lit("xcf")) return FileType::ExtXcf;
            if (v == lit("xls")) return FileType::ExtXls;
            if (v == lit("xml")) return FileType::ExtXml;
            break;
        case 'y':
            if (v == lit("yml")) return FileType::ExtYml;
            break;
        case 'z':
            if (v == lit("zip")) return FileType::ExtZip;
            if (v == lit("zst")) return FileType::ExtZst;
            break;
        default: break;
        }

        return FileType::Unknown;
    }

    static inline FileType categorizeLen4(uint64_t v, char c0) {
        switch (c0) {
        case 'a':
            if (v == lit("aiff")) return FileType::ExtAiff;
            if (v == lit("avif")) return FileType::ExtAvif;
            break;
        case 'c':
            if (v == lit("conf")) return FileType::ExtConf;
            if (v == lit("cpio")) return FileType::ExtCpio;
            break;
        case 'd':
            if (v == lit("docx")) return FileType::ExtDocx;
            break;
        case 'e':
            if (v == lit("epub")) return FileType::ExtEpub;
            break;
        case 'f':
            if (v == lit("file")) return FileType::ExtFile;
            if (v == lit("flac")) return FileType::ExtFlac;
            break;
        case 'h':
            if (v == lit("heic")) return FileType::ExtHeic;
            if (v == lit("html")) return FileType::ExtHtml;
            break;
        case 'j':
            if (v == lit("java")) return FileType::ExtJava;
            if (v == lit("jpeg")) return FileType::ExtJpeg;
            if (v == lit("json")) return FileType::ExtJson;
            break;
        case 'l':
            if (v == lit("lzma")) return FileType::ExtLzma;
            break;
        case 'm':
            if (v == lit("m2ts")) return FileType::ExtM2ts;
            if (v == lit("mpeg")) return FileType::ExtMpeg;
            break;
        case 'o':
            if (v == lit("opus")) return FileType::ExtOpus;
            break;
        case 'p':
            if (v == lit("part")) return FileType::ExtPart;
            if (v == lit("pptx")) return FileType::ExtPptx;
            break;
        case 's':
            if (v == lit("scss")) return FileType::ExtScss;
            if (v == lit("snap")) return FileType::ExtSnap;
            break;
        case 't':
            if (v == lit("tbz2")) return FileType::ExtTbz2;
            if (v == lit("tiff")) return FileType::ExtTiff;
            if (v == lit("toml")) return FileType::ExtToml;
            if (v == lit("tzst")) return FileType::ExtTzst;
            break;
        case 'v':
            if (v == lit("vmdk")) return FileType::ExtVmdk;
            break;
        case 'w':
            if (v == lit("wasm")) return FileType::ExtWasm;
            if (v == lit("webm")) return FileType::ExtWebm;
            if (v == lit("webp")) return FileType::ExtWebp;
            break;
        case 'x':
            if (v == lit("xlsx")) return FileType::ExtXlsx;
            if (v == lit("xlsm")) return FileType::ExtXlsm;
            break;
        case 'y':
            if (v == lit("yaml")) return FileType::ExtYaml;
            break;
        case 'z':
            if (v == lit("zstd")) return FileType::ExtZstd;
            break;
        default: break;
        }

        return FileType::Unknown;
    }

    static inline FileType categorizeLen5(uint64_t v, char c0) {
        switch (c0) {
        case 'c':
            if (v == lit("class")) return FileType::ExtClass;
            break;
        case 'd':
            if (v == lit("dylib")) return FileType::ExtDylib;
            break;
        case 'q':
            if (v == lit("qcow2")) return FileType::ExtQcow2;
            break;
        case 'w':
            if (v == lit("woff2")) return FileType::ExtWoff2;
            break;
        default: break;
        }

        return FileType::Unknown;
    }

    static inline FileType categorizeLen6(uint64_t v, char c0) {
        switch (c0) {
        case 's':
            if (v == lit("sqlite")) return FileType::ExtSqlite;
            break;
        default: break;
        }

        return FileType::Unknown;
    }

    static inline FileType categorizeLen7(uint64_t v, char c0) {
        switch (c0) {
        case 'd':
            if (v == lit("desktop")) return FileType::ExtDesktop;
            break;
        case 'f':
            if (v == lit("flatpak")) return FileType::ExtFlatpak;
            break;
        case 'j':
            if (v == lit("journal")) return FileType::ExtJournal;
            break;
        case 's':
            if (v == lit("service")) return FileType::ExtService;
            if (v == lit("sqlite3")) return FileType::ExtSqlite3;
            break;
        default: break;
        }

        return FileType::Unknown;
    }

    static inline FileType categorizeLen8(uint64_t v, char c0) {
        switch (c0) {
        case 'a':
            if (v == lit("appimage")) return FileType::ExtAppImage;
            break;
        case 'j':
            if (v == lit("journal~")) return FileType::ExtJournalTilde;
            break;
        default: break;
        }

        return FileType::Unknown;
    }

    static inline FileType categorizeLen10(const char *ext, size_t len, char c0) {
        switch (c0) {
        case 'c':
            if (equalsLiteralIgnoreCase(ext, len, "commitmeta")) return FileType::ExtCommitMeta;
            if (equalsLiteralIgnoreCase(ext, len, "crdownload")) return FileType::ExtCrdownload;
            break;
        default: break;
        }

        return FileType::Unknown;
    }
};

class FileCategoryCounter final {
public:
    struct Item {
        FileCategory category = FileCategory::Unknown;
        uint64_t count = 0;
        uint64_t totalSize = 0;
    };

    struct TypeItem {
        FileType type = FileType::Unknown;
        uint64_t count = 0;
        uint64_t totalSize = 0;
    };

    using Items = std::array<Item, FileCategorizer::kCategoryCount>;
    using TypeItems = std::array<TypeItem, FileCategorizer::kTypeCount>;

    explicit FileCategoryCounter(const DirEntryStore &entryStore)
        : entryStore_(entryStore) {
        reset();
    }

    void reset() {
        for (size_t i = 0; i < items_.size(); ++i) {
            items_[i].category = static_cast<FileCategory>(i);
            items_[i].count = 0;
            items_[i].totalSize = 0;
        }

        for (size_t i = 0; i < typeItems_.size(); ++i) {
            typeItems_[i].type = static_cast<FileType>(i);
            typeItems_[i].count = 0;
            typeItems_[i].totalSize = 0;
        }
    }

    void countTree(EntryRef root) {
        reset();
        if (!root.valid()) return;

        const DirEntry &rootEntry = entryStore_[root];
        if (rootEntry.isFile()) {
            countFile(rootEntry);
            return;
        }

        std::vector<EntryRef> stack;
        stack.reserve(256);
        stack.push_back(root);

        EntryRef child = rootEntry.firstChild;
        bool dirPopped = false;
        while (!stack.empty() && child.valid()) {
            const DirEntry &entry = entryStore_[child];
            if (entry.isDir() && entry.childCount > 0 && !dirPopped) {
                stack.push_back(child);
                child = entry.firstChild;
                continue;
            }

            if (entry.isFile()) countFile(entry);

            dirPopped = false;
            child = entry.nextSibling;
            if (!child.valid()) {
                child = stack.back();
                stack.pop_back();
                dirPopped = true;
            }
        }
    }

    const Items &items() const { return items_; }
    const TypeItems &typeItems() const { return typeItems_; }

private:
    void countFile(const DirEntry &entry) {
        const FileType type = entry.fileType;
        const uint64_t totalSize = layoutSizeOf(entry);

        TypeItem &typeItem = typeItems_[FileCategorizer::typeIndex(type)];
        ++typeItem.count;
        typeItem.totalSize += totalSize;

        Item &item = items_[FileCategorizer::categoryIndex(FileCategorizer::categoryForType(type))];
        ++item.count;
        item.totalSize += totalSize;
    }

    const DirEntryStore &entryStore_;
    Items items_{};
    TypeItems typeItems_{};
};

inline constexpr std::array<ldirstat::FileCategory, ldirstat::FileCategorizer::kTypeCount>
    ldirstat::FileCategorizer::kTypeCategories = ldirstat::FileCategorizer::buildTypeCategories();
inline constexpr std::array<std::string_view, ldirstat::FileCategorizer::kTypeCount> ldirstat::FileCategorizer::kTypeExtensions =
    ldirstat::FileCategorizer::buildTypeExtensions();
inline constexpr std::array<const char *, ldirstat::FileCategorizer::kTypeCount> ldirstat::FileCategorizer::kTypeDisplayNames =
    ldirstat::FileCategorizer::buildTypeDisplayNames();

} // namespace ldirstat
