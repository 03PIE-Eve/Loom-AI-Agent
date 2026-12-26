/**
 * @file directory_junction.hpp
 * @brief 为 Windows 本地目录边界测试创建真实的 NTFS 联接。
 */
#pragma once

#include <QByteArray>
#include <QDir>
#include <cstring>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

namespace loom_ai::test {

/**
 * @brief 在临时目录内创建指向本机绝对路径的联接，无需创建符号链接的特权。
 * @param path 尚不存在的联接目录，成功后由调用方用 RemoveDirectoryW 解除。
 * @param destination 已存在的本机目标目录。
 * @return 仅在成功写入挂载点重解析记录时返回 true。
 */
inline bool createDirectoryJunction(const QString& path, const QString& destination)
{
    const auto native = QDir::toNativeSeparators(destination);
    const auto target = QStringLiteral("\\??\\") + native;
    /** @brief 挂载点重解析记录的固定字段，路径偏移量以字节为单位。 */
    struct Header {
        DWORD tag;
        WORD length, reserved, subOffset, subLength, printOffset, printLength;
    };
    static_assert(sizeof(Header) == 16);
    // 两个 UTF-16 路径均带终止符，先验证总字节数再缩窄长度字段。
    const auto size = sizeof(Header) + (size_t(target.size()) + native.size() + 2) * sizeof(WCHAR);
    if (size > MAXIMUM_REPARSE_DATA_BUFFER_SIZE || !QDir().mkdir(path)) return false;
    const WORD subBytes = WORD(target.size() * 2), printBytes = WORD(native.size() * 2);
    const Header header{IO_REPARSE_TAG_MOUNT_POINT, WORD(size - 8), 0, 0, subBytes,
                        WORD(subBytes + 2), printBytes};
    QByteArray buffer(int(header.length) + 8, '\0');
    std::memcpy(buffer.data(), &header, sizeof(header));
    std::memcpy(buffer.data() + sizeof(header), target.utf16(), subBytes);
    std::memcpy(buffer.data() + sizeof(header) + header.printOffset, native.utf16(), printBytes);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD ignored = 0;
    const auto ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer.data(), DWORD(buffer.size()),
                                    nullptr, 0, &ignored, nullptr);
    CloseHandle(handle);
    return ok != FALSE;
}

} // namespace loom_ai::test
