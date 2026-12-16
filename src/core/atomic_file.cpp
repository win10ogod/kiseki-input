#include "core/atomic_file.hpp"
#include "core/utf8_path.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <system_error>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace kiseki::core {
namespace {
std::string file_error(std::string_view operation, const std::filesystem::path& path) {
    return std::string{operation} + ": " + path_to_utf8(path);
}
}

bool write_file_atomically(
    const std::filesystem::path& target,
    std::string_view payload,
    std::string& error) {
    std::error_code ec;
    const auto sym_status = std::filesystem::symlink_status(target, ec);
    if (!ec && std::filesystem::is_symlink(sym_status)) {
        error = file_error("refusing to write through symlink", target);
        return false;
    }
    if (!ec && std::filesystem::is_directory(sym_status)) {
        error = file_error("output path is a directory", target);
        return false;
    }

    const auto parent = target.parent_path().empty() ? std::filesystem::path{"."} : target.parent_path();
    static std::atomic<std::uint64_t> counter{0};
    const auto stamp = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());

    std::filesystem::path temp_path;
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 32; ++attempt) {
        temp_path = parent / (".kiseki-write-" + std::to_string(stamp) + "-" +
                              std::to_string(counter.fetch_add(1)) + ".tmp");
        handle = CreateFileW(
            temp_path.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_TEMPORARY,
            nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            break;
        }
        if (GetLastError() != ERROR_FILE_EXISTS) {
            error = file_error("failed to create temporary file", temp_path);
            return false;
        }
    }
    if (handle == INVALID_HANDLE_VALUE) {
        error = file_error("failed to allocate temporary file", target);
        return false;
    }

    std::size_t written_total = 0;
    bool write_ok = true;
    while (written_total < payload.size()) {
        const auto chunk = static_cast<DWORD>(
            std::min<std::size_t>(payload.size() - written_total, 1024U * 1024U));
        DWORD written = 0;
        if (!WriteFile(handle, payload.data() + written_total, chunk, &written, nullptr) || written == 0) {
            write_ok = false;
            break;
        }
        written_total += written;
    }
    if (write_ok && !FlushFileBuffers(handle)) {
        write_ok = false;
    }
    CloseHandle(handle);
    if (!write_ok) {
        std::filesystem::remove(temp_path, ec);
        error = file_error("failed to write file", target);
        return false;
    }

    const auto final_sym = std::filesystem::symlink_status(target, ec);
    if (!ec && std::filesystem::is_symlink(final_sym)) {
        std::filesystem::remove(temp_path, ec);
        error = file_error("refusing to replace symlink file", target);
        return false;
    }
    if (!MoveFileExW(temp_path.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(temp_path, ec);
        error = file_error("failed to replace file", target);
        return false;
    }
    return true;
#else
    int fd = -1;
    for (int attempt = 0; attempt < 32; ++attempt) {
        temp_path = parent / (".kiseki-write-" + std::to_string(stamp) + "-" +
                              std::to_string(counter.fetch_add(1)) + ".tmp");
        fd = open(temp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            break;
        }
        if (errno != EEXIST) {
            error = file_error("failed to create temporary file", temp_path);
            return false;
        }
    }
    if (fd < 0) {
        error = file_error("failed to allocate temporary file", target);
        return false;
    }

    std::size_t written_total = 0;
    bool write_ok = true;
    while (written_total < payload.size()) {
        const ssize_t written = write(fd, payload.data() + written_total, payload.size() - written_total);
        if (written <= 0) {
            if (written < 0 && errno == EINTR) {
                continue;
            }
            write_ok = false;
            break;
        }
        written_total += static_cast<std::size_t>(written);
    }
    if (write_ok && fsync(fd) != 0) {
        write_ok = false;
    }
    if (close(fd) != 0) {
        write_ok = false;
    }
    if (!write_ok) {
        std::filesystem::remove(temp_path, ec);
        error = file_error("failed to write file", target);
        return false;
    }

    const auto final_sym = std::filesystem::symlink_status(target, ec);
    if (!ec && std::filesystem::is_symlink(final_sym)) {
        std::filesystem::remove(temp_path, ec);
        error = file_error("refusing to replace symlink file", target);
        return false;
    }
    if (rename(temp_path.c_str(), target.c_str()) != 0) {
        const int saved_errno = errno;
        std::filesystem::remove(temp_path, ec);
        error = file_error("failed to replace file", target) + ": " + std::strerror(saved_errno);
        return false;
    }
    return true;
#endif
}

}
