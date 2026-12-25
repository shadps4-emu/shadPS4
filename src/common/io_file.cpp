// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <vector>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/error.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"

#ifdef _WIN32
#include "common/ntapi.h"

#include <io.h>
#include <share.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef _MSC_VER
#define fileno _fileno
#define fseeko _fseeki64
#define ftello _ftelli64
#endif

namespace Common::FS {

namespace fs = std::filesystem;

namespace {

#ifdef _WIN32

std::optional<FileInfo> GetFileInfoFromHandle(HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION stat{};
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandle(handle, &stat) ||
        !GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic))) {
        return std::nullopt;
    }
    FileInfo info{};
    FILE_ID_INFO id{};
    if (GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof(id))) {
        info.identity.device = id.VolumeSerialNumber;
        std::memcpy(&info.identity.file_lo, id.FileId.Identifier, sizeof(u64));
        std::memcpy(&info.identity.file_hi, id.FileId.Identifier + sizeof(u64), sizeof(u64));
    } else {
        info.identity.device = stat.dwVolumeSerialNumber;
        info.identity.file_lo = (u64{stat.nFileIndexHigh} << 32) | stat.nFileIndexLow;
    }
    info.size = (u64{stat.nFileSizeHigh} << 32) | stat.nFileSizeLow;
    info.is_directory = (stat.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    const auto set_time = [](const LARGE_INTEGER& time, s64& seconds, s64& nanoseconds) {
        const u64 ticks = static_cast<u64>(time.QuadPart);
        seconds = static_cast<s64>(ticks / 10'000'000) - 11'644'473'600;
        nanoseconds = static_cast<s64>(ticks % 10'000'000) * 100;
    };
    set_time(basic.LastWriteTime, info.mtime_sec, info.mtime_nsec);
    set_time(basic.LastAccessTime, info.atime_sec, info.atime_nsec);
    set_time(basic.ChangeTime, info.ctime_sec, info.ctime_nsec);
    return info;
}

#else

FileInfo GetFileInfoFromStat(const struct stat& stat) {
    FileInfo info{};
    info.identity.device = static_cast<u64>(stat.st_dev);
    info.identity.file_lo = static_cast<u64>(stat.st_ino);
    info.size = static_cast<u64>(stat.st_size);
    info.is_directory = S_ISDIR(stat.st_mode);
#ifdef __APPLE__
    info.mtime_sec = stat.st_mtimespec.tv_sec;
    info.mtime_nsec = stat.st_mtimespec.tv_nsec;
    info.atime_sec = stat.st_atimespec.tv_sec;
    info.atime_nsec = stat.st_atimespec.tv_nsec;
    info.ctime_sec = stat.st_ctimespec.tv_sec;
    info.ctime_nsec = stat.st_ctimespec.tv_nsec;
#else
    info.mtime_sec = stat.st_mtim.tv_sec;
    info.mtime_nsec = stat.st_mtim.tv_nsec;
    info.atime_sec = stat.st_atim.tv_sec;
    info.atime_nsec = stat.st_atim.tv_nsec;
    info.ctime_sec = stat.st_ctim.tv_sec;
    info.ctime_nsec = stat.st_ctim.tv_nsec;
#endif
    return info;
}

#endif

#ifdef _WIN32

[[nodiscard]] constexpr const wchar_t* AccessModeToWStr(FileAccessMode mode, FileType type) {
    switch (type) {
    case FileType::BinaryFile:
        switch (mode) {
        case FileAccessMode::Read:
            return L"rb";
        case FileAccessMode::Append:
            return L"ab";
        case FileAccessMode::Write:
        case FileAccessMode::ReadWrite:
            return L"r+b";
        case FileAccessMode::ReadAppend:
            return L"a+b";
        case FileAccessMode::Create:
            return L"wb";
        }
        break;
    case FileType::TextFile:
        switch (mode) {
        case FileAccessMode::Read:
            return L"r";
        case FileAccessMode::Append:
            return L"a";
        case FileAccessMode::Write:
        case FileAccessMode::ReadWrite:
            return L"r+";
        case FileAccessMode::ReadAppend:
            return L"a+";
        case FileAccessMode::Create:
            return L"w";
        }
        break;
    }

    return L"";
}

[[nodiscard]] constexpr int ToWindowsFileShareFlag(FileShareFlag flag) {
    switch (flag) {
    case FileShareFlag::ShareNone:
    default:
        return _SH_DENYRW;
    case FileShareFlag::ShareReadOnly:
        return _SH_DENYWR;
    case FileShareFlag::ShareWriteOnly:
        return _SH_DENYRD;
    case FileShareFlag::ShareReadWrite:
        return _SH_DENYNO;
    }
}

#else

[[nodiscard]] constexpr const char* AccessModeToStr(FileAccessMode mode, FileType type) {
    switch (type) {
    case FileType::BinaryFile:
        switch (mode) {
        case FileAccessMode::Read:
            return "rb";
        case FileAccessMode::Append:
            return "ab";
        case FileAccessMode::Write:
        case FileAccessMode::ReadWrite:
            return "r+b";
        case FileAccessMode::ReadAppend:
            return "a+b";
        case FileAccessMode::Create:
            return "wb";
        }
        break;
    case FileType::TextFile:
        switch (mode) {
        case FileAccessMode::Read:
            return "r";
        case FileAccessMode::Append:
            return "a";
        case FileAccessMode::Write:
        case FileAccessMode::ReadWrite:
            return "r+";
        case FileAccessMode::ReadAppend:
            return "a+";
        case FileAccessMode::Create:
            return "w";
        }
        break;
    }

    return "";
}

#endif

[[nodiscard]] constexpr int ToSeekOrigin(SeekOrigin origin) {
    switch (origin) {
    case SeekOrigin::SetOrigin:
        return SEEK_SET;
    case SeekOrigin::CurrentPosition:
        return SEEK_CUR;
    case SeekOrigin::End:
        return SEEK_END;
    default:
        UNREACHABLE_MSG("Impossible SeekOrigin {}", static_cast<u32>(origin));
    }
}

} // Anonymous namespace

IOFile::IOFile() = default;

IOFile::IOFile(const std::string& path, FileAccessMode mode, FileType type, FileShareFlag flag) {
    Open(path, mode, type, flag);
}

IOFile::IOFile(std::string_view path, FileAccessMode mode, FileType type, FileShareFlag flag) {
    Open(path, mode, type, flag);
}

IOFile::IOFile(const fs::path& path, FileAccessMode mode, FileType type, FileShareFlag flag) {
    Open(path, mode, type, flag);
}

IOFile::~IOFile() {
    Close();
}

IOFile::IOFile(IOFile&& other) noexcept {
    std::swap(file_path, other.file_path);
    std::swap(file_access_mode, other.file_access_mode);
    std::swap(file_type, other.file_type);
    std::swap(file, other.file);
    std::swap(file_mapping, other.file_mapping);
    std::swap(file_mapping_size, other.file_mapping_size);
}

IOFile& IOFile::operator=(IOFile&& other) noexcept {
    std::swap(file_path, other.file_path);
    std::swap(file_access_mode, other.file_access_mode);
    std::swap(file_type, other.file_type);
    std::swap(file, other.file);
    std::swap(file_mapping, other.file_mapping);
    std::swap(file_mapping_size, other.file_mapping_size);
    return *this;
}

int IOFile::Open(const fs::path& path, FileAccessMode mode, FileType type, FileShareFlag flag) {
    Close();

    file_path = path;
    file_access_mode = mode;
    file_type = type;

    errno = 0;
    int result = 0;

#ifdef _WIN32
    if (flag != FileShareFlag::ShareNone) {
        file = _wfsopen(path.c_str(), AccessModeToWStr(mode, type), ToWindowsFileShareFlag(flag));
        result = errno;
    } else {
        result = _wfopen_s(&file, path.c_str(), AccessModeToWStr(mode, type));
    }
#else
    file = std::fopen(path.c_str(), AccessModeToStr(mode, type));
    result = errno;
#endif

    if (!IsOpen()) {
        const auto ec = std::error_code{result, std::generic_category()};
        LOG_ERROR(Common_Filesystem, "Failed to open the file at path={}, error_message={}",
                  PathToUTF8String(file_path), ec.message());
    }

    return result;
}

void IOFile::Close() {
    if (!IsOpen()) {
        return;
    }

    errno = 0;

    const auto close_result = std::fclose(file) == 0;

    if (!close_result) {
        const auto ec = std::error_code{errno, std::generic_category()};
        LOG_ERROR(Common_Filesystem, "Failed to close the file at path={}, ec_message={}",
                  PathToUTF8String(file_path), ec.message());
    }

    file = nullptr;

#ifdef _WIN64
    if (file_mapping && file_access_mode == FileAccessMode::ReadWrite) {
        CloseHandle(std::bit_cast<HANDLE>(file_mapping));
    }
    file_mapping = 0;
    file_mapping_size = 0;
#endif
}

void IOFile::Unlink() {
    if (!IsOpen()) {
        return;
    }

    // Mark the file for deletion
    // TODO: Also remove the file path?
#ifdef _WIN64
    FILE_DISPOSITION_INFORMATION disposition;
    IO_STATUS_BLOCK iosb;

    const int fd = fileno(file);
    HANDLE hfile = reinterpret_cast<HANDLE>(_get_osfhandle(fd));

    disposition.DeleteFile = TRUE;
    NtSetInformationFile(hfile, &iosb, &disposition, sizeof(disposition),
                         FileDispositionInformation);
#else
    if (unlink(file_path.c_str()) != 0) {
        const auto ec = std::error_code{errno, std::generic_category()};
        LOG_ERROR(Common_Filesystem, "Failed to unlink the file at path={}, ec_message={}",
                  PathToUTF8String(file_path), ec.message());
    }
#endif
}

uintptr_t IOFile::GetFileMapping() {
#ifdef _WIN64
    if (!IsOpen()) {
        return 0;
    }
    const int fd = fileno(file);
    HANDLE hfile = reinterpret_cast<HANDLE>(_get_osfhandle(fd));
    if (file_access_mode != FileAccessMode::ReadWrite) {
        if (!file_mapping) {
            file_mapping = std::bit_cast<uintptr_t>(hfile);
        }
        return file_mapping;
    }

    const u64 cur_size = GetSize();
    if (cur_size == 0) {
        if (file_mapping) {
            CloseHandle(std::bit_cast<HANDLE>(file_mapping));
            file_mapping = 0;
            file_mapping_size = 0;
        }
        return 0;
    }
    if (file_mapping && cur_size <= file_mapping_size) {
        return file_mapping;
    }
    if (file_mapping) {
        CloseHandle(std::bit_cast<HANDLE>(file_mapping));
        file_mapping = 0;
        file_mapping_size = 0;
    }

    HANDLE mapping = nullptr;
    HANDLE exec_file = ReOpenFile(hfile, GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, 0);
    if (exec_file == INVALID_HANDLE_VALUE) {
        exec_file = ReOpenFile(hfile, GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    }
    if (exec_file != INVALID_HANDLE_VALUE) {
        mapping = CreateFileMapping2(exec_file, NULL, FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE,
                                     PAGE_EXECUTE_READWRITE, SEC_COMMIT, 0, NULL, NULL, 0);
        CloseHandle(exec_file);
    }
    if (!mapping) {
        mapping = CreateFileMapping2(hfile, NULL, FILE_MAP_READ | FILE_MAP_WRITE, PAGE_READWRITE,
                                     SEC_COMMIT, 0, NULL, NULL, 0);
    }

    file_mapping = std::bit_cast<uintptr_t>(mapping);
    if (file_mapping) {
        file_mapping_size = cur_size;
    } else {
        LOG_WARNING(Common_Filesystem, "CreateFileMapping2 failed for {}: {}",
                    PathToUTF8String(file_path), Common::GetLastErrorMsg());
    }
    return file_mapping;
#else
    if (!file_mapping) {
        file_mapping = fileno(file);
    }
    return file_mapping;
#endif
}

std::string IOFile::ReadString(size_t length) const {
    std::vector<char> string_buffer(length);

    const auto chars_read = ReadSpan<char>(string_buffer);
    const auto string_size = chars_read != length ? chars_read : length;

    return std::string{string_buffer.data(), string_size};
}

bool IOFile::Flush() const {
    if (!IsOpen()) {
        return false;
    }

    errno = 0;

#ifdef _WIN32
    const auto flush_result = std::fflush(file) == 0;
#else
    const auto flush_result = std::fflush(file) == 0;
#endif

    if (!flush_result) {
        const auto ec = std::error_code{errno, std::generic_category()};
        LOG_ERROR(Common_Filesystem, "Failed to flush the file at path={}, ec_message={}",
                  PathToUTF8String(file_path), ec.message());
    }

    return flush_result;
}

bool IOFile::Commit() const {
    if (!IsOpen()) {
        return false;
    }

    errno = 0;

#ifdef _WIN32
    const auto commit_result = std::fflush(file) == 0 && _commit(fileno(file)) == 0;
#else
    const auto commit_result = std::fflush(file) == 0 && fsync(fileno(file)) == 0;
#endif

    if (!commit_result) {
        const auto ec = std::error_code{errno, std::generic_category()};
        LOG_ERROR(Common_Filesystem, "Failed to commit the file at path={}, ec_message={}",
                  PathToUTF8String(file_path), ec.message());
    }

    return commit_result;
}

bool IOFile::SetSize(u64 size) const {
    if (!IsOpen()) {
        return false;
    }

    errno = 0;

#ifdef _WIN32
    const auto set_size_result = _chsize_s(fileno(file), static_cast<s64>(size)) == 0;
#else
    const auto set_size_result = ftruncate(fileno(file), static_cast<s64>(size)) == 0;
#endif

    if (!set_size_result) {
        const auto ec = std::error_code{errno, std::generic_category()};
        LOG_ERROR(Common_Filesystem, "Failed to resize the file at path={}, size={}, ec_message={}",
                  PathToUTF8String(file_path), size, ec.message());
    }

    return set_size_result;
}

std::optional<FileInfo> GetFileInfo(const std::filesystem::path& path) {
#ifdef _WIN32
    const HANDLE handle =
        CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    const auto info = GetFileInfoFromHandle(handle);
    CloseHandle(handle);
    return info;
#else
    struct stat stat{};
    if (::stat(path.c_str(), &stat) != 0) {
        return std::nullopt;
    }
    return GetFileInfoFromStat(stat);
#endif
}

std::optional<FileInfo> IOFile::GetInfo() const {
    if (!IsOpen()) {
        return std::nullopt;
    }
#ifdef _WIN32
    const auto handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
    if (handle == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }
    return GetFileInfoFromHandle(handle);
#else
    struct stat stat{};
    if (::fstat(fileno(file), &stat) != 0) {
        return std::nullopt;
    }
    return GetFileInfoFromStat(stat);
#endif
}

u64 IOFile::GetSize() const {
    if (!IsOpen()) {
        return 0;
    }

    // Flush any unwritten buffered data into the file prior to retrieving the file size.
    std::fflush(file);

    std::error_code ec;

    const auto file_size = fs::file_size(file_path, ec);

    if (ec) {
        LOG_ERROR(Common_Filesystem, "Failed to retrieve the file size of path={}, ec_message={}",
                  PathToUTF8String(file_path), ec.message());
        return 0;
    }

    return file_size;
}

bool IOFile::Seek(s64 offset, SeekOrigin origin) const {
    if (!IsOpen()) {
        return false;
    }

    errno = 0;

    const auto seek_result = fseeko(file, offset, ToSeekOrigin(origin)) == 0;

    if (!seek_result) {
        const auto ec = std::error_code{errno, std::generic_category()};
        LOG_ERROR(Common_Filesystem,
                  "Failed to seek the file at path={}, offset={}, origin={}, ec_message={}",
                  PathToUTF8String(file_path), offset, static_cast<u32>(origin), ec.message());
    }

    return seek_result;
}

s64 IOFile::Tell() const {
    if (!IsOpen()) {
        return 0;
    }

    errno = 0;

    return ftello(file);
}

u64 GetDirectorySize(const std::filesystem::path& path) {
    if (!fs::exists(path)) {
        return 0;
    }

    u64 total = 0;
    for (const auto& entry : fs::recursive_directory_iterator(path)) {
        if (fs::is_regular_file(entry.path())) {
            total += fs::file_size(entry.path());
        }
    }
    return total;
}

} // namespace Common::FS
