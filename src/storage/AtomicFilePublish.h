#pragma once

#include <QByteArray>
#include <QFile>
#include <QString>

#include <cerrno>

#if defined(Q_OS_UNIX)
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#if defined(Q_OS_LINUX)
#include <sys/syscall.h>
#endif
#elif defined(Q_OS_WIN)
#include <windows.h>
#endif

namespace lightning::filepublish {

enum class Result { Done, NameTaken, Unsupported, Failed };

inline Result publishByRename(const QString &tempPath, const QString &target)
{
#if defined(Q_OS_WIN)
    if (::MoveFileW(reinterpret_cast<LPCWSTR>(tempPath.utf16()),
                    reinterpret_cast<LPCWSTR>(target.utf16())))
        return Result::Done;
    const DWORD error = ::GetLastError();
    if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
        return Result::NameTaken;
    return Result::Failed;
#elif defined(Q_OS_LINUX) && defined(SYS_renameat2)
    const QByteArray from = QFile::encodeName(tempPath);
    const QByteArray to = QFile::encodeName(target);
#ifdef RENAME_NOREPLACE
    constexpr unsigned noReplace = RENAME_NOREPLACE;
#else
    constexpr unsigned noReplace = 1u;
#endif
    if (::syscall(SYS_renameat2, AT_FDCWD, from.constData(), AT_FDCWD,
                  to.constData(), noReplace)
        == 0)
        return Result::Done;
    if (errno == EEXIST)
        return Result::NameTaken;
    if (errno == EINVAL || errno == ENOSYS || errno == ENOTSUP
        || errno == EOPNOTSUPP)
        return Result::Unsupported;
    return Result::Failed;
#elif defined(Q_OS_DARWIN) && defined(RENAME_EXCL)
    if (::renameatx_np(AT_FDCWD, QFile::encodeName(tempPath).constData(),
                       AT_FDCWD, QFile::encodeName(target).constData(),
                       RENAME_EXCL)
        == 0)
        return Result::Done;
    if (errno == EEXIST)
        return Result::NameTaken;
    return Result::Unsupported;
#else
    return Result::Unsupported;
#endif
}

inline Result publishNoReplace(const QString &tempPath, const QString &target)
{
#if defined(Q_OS_WIN)
    return publishByRename(tempPath, target);
#else
    // A hard link is an atomic create-if-absent; there is no copy fallback,
    // which could publish through a symlink or leave a partial destination.
    if (::link(QFile::encodeName(tempPath).constData(),
               QFile::encodeName(target).constData()) == 0)
        return Result::Done;
    if (errno == EEXIST)
        return Result::NameTaken;
    if (errno == EPERM || errno == EOPNOTSUPP)
        return publishByRename(tempPath, target);
    return Result::Failed;
#endif
}

}
