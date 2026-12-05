/**
 * @file fsutil.cpp
 * @brief 本地文件系统的持久化写入、容量检查、实例锁与目录遍历。
 *
 * 约束：
 *   - 落盘顺序固定：写临时文件 → fsync 文件 → rename → fsync 父目录。
 *   - ENOSPC 与 EDQUOT 一律映射为 507，不退化到 500；客户端据此等待容量恢复。
 *   - 目录遍历用已打开的 fd 与 fstatat(O_NOFOLLOW)，不跟随遍历期间被替换的链接。
 */

#include "common/fsutil.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <system_error>

#include "common/crypto.h"
#include "common/error.h"

namespace sp {
namespace {

// 以当前 errno 抛出文件系统错误，附带操作名与路径。
[[noreturn]] void throwErrno(const std::string &strWhat, const fs::path &pathFile) {
    throwFsError(errno, strWhat + ": " + pathFile.string());
}

// 写满整个缓冲区，EINTR 后重试。
//
// - 短写是正常路径：循环推进 vData 直到写空，任一次出错即抛。
void writeAllFd(int hFd, std::string_view vData, const fs::path &pathFile) {
    while (!vData.empty()) {
        const ssize_t nWritten = ::write(hFd, vData.data(), vData.size());
        if (nWritten < 0) {
            if (errno == EINTR) {
                continue;
            }
            throwErrno("写入失败", pathFile);
        }
        vData.remove_prefix(static_cast<size_t>(nWritten));
    }
}

}  // namespace

// 校验写入需求与最低剩余比例，不满足即抛 insufficientStorage。
//
// - 容量读不到（为 0）按不足处理，不放行写入。
// - 先比绝对可用量，再比写入后的可用比例。
void assertFreeCapacity(const SpaceInfo &infoSpace, uint64_t u64Demand, double dMinFreeRatio) {
    if (infoSpace.m_u64Capacity == 0) {
        throw err::insufficientStorage("无法读取文件系统容量");
    }
    if (infoSpace.m_u64Available < u64Demand) {
        throw err::insufficientStorage("可用空间不足");
    }
    const double dAfter = static_cast<double>(infoSpace.m_u64Available - u64Demand) /
                          static_cast<double>(infoSpace.m_u64Capacity);
    if (dAfter < dMinFreeRatio) {
        throw err::insufficientStorage("写入后可用空间将低于阈值");
    }
}

void throwFsError(int nErrno, const std::string &strWhat) {
    // ENOSPC/EDQUOT 映射为 507（设计文档 §9.1）。
    //
    // - 空间检查是写入前的预估，并发写入或其他进程占盘时会预估通过而实际写满。
    // - 退化成 500 会让客户端当成不可重试的内部故障；507 才是等待容量恢复的信号。
    // - EDQUOT（配额耗尽）与 ENOSPC 同义，走同一分支。
    if (nErrno == ENOSPC || nErrno == EDQUOT) {
        throw err::insufficientStorage(strWhat + "：磁盘空间不足（" +
                                       std::strerror(nErrno) + "）");
    }
    throw std::system_error(nErrno, std::generic_category(), strWhat);
}

// fsync 目录本身，让新建或改名的目录项落盘。
void fsyncDir(const fs::path &pathDir) {
    const int hFd = ::open(pathDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (hFd < 0) {
        throwErrno("打开目录失败", pathDir);
    }
    const int nRc = ::fsync(hFd);
    const int nSaved = errno;
    ::close(hFd);
    if (nRc != 0) {
        errno = nSaved;
        throwErrno("目录 fsync 失败", pathDir);
    }
}

// 递归创建目录，并在创建成功后 fsync 父目录。
//
// - 已存在即返回，不校验该路径是否为目录。
void ensureDir(const fs::path &pathDir) {
    if (pathDir.empty() || fs::exists(pathDir)) {
        return;
    }
    const fs::path pathParent = pathDir.parent_path();
    if (!pathParent.empty() && !fs::exists(pathParent)) {
        ensureDir(pathParent);
    }
    std::error_code resEc;
    if (fs::create_directory(pathDir, resEc) && !pathParent.empty()) {
        fsyncDir(pathParent);
    } else if (resEc) {
        // 目录项本身也占空间或 inode：容量不足同样映射为 507（§9.1）。
        throwFsError(resEc.value(), "创建目录失败: " + pathDir.string());
    }
}

// rename 后 fsync 目标父目录，跨目录时再 fsync 源父目录。
//
// - 目录项写入也可能因空间或配额不足失败，ENOSPC/EDQUOT 归为容量错误。
void durableRename(const fs::path &pathFrom, const fs::path &pathTo) {
    std::error_code resEc;
    fs::rename(pathFrom, pathTo, resEc);
    if (resEc) {
        // 目录项写入也可能因空间/配额不足失败，同样归为容量错误。
        if (resEc.value() == ENOSPC || resEc.value() == EDQUOT) {
            throw err::insufficientStorage("重命名失败：磁盘空间不足（" + resEc.message() + "）");
        }
        throw std::system_error(resEc, "重命名失败: " + pathFrom.string() + " -> " + pathTo.string());
    }
    fsyncDir(pathTo.parent_path());
    if (pathFrom.parent_path() != pathTo.parent_path()) {
        fsyncDir(pathFrom.parent_path());
    }
}

// 原子写入文件：临时文件 → fsync → rename → fsync 父目录。
//
// - 临时文件以 O_EXCL 创建，失败路径删除残留后重新抛出原异常。
// - 读到的文件要么是旧内容，要么是完整的新内容，不出现半截。
void durableWriteFile(const fs::path &pathFile, std::string_view vData, mode_t uMode) {
    const fs::path pathDir = pathFile.parent_path();
    ensureDir(pathDir);
    const fs::path pathTemp = pathDir / (pathFile.filename().string() + "." + randomId() + ".tmp");
    int hFd = ::open(pathTemp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, uMode);
    if (hFd < 0) {
        throwErrno("创建文件失败", pathTemp);
    }
    try {
        writeAllFd(hFd, vData, pathTemp);
        if (::fsync(hFd) != 0) {
            throwErrno("文件 fsync 失败", pathTemp);
        }
    } catch (...) {
        ::close(hFd);
        removeFile(pathTemp);
        throw;
    }
    ::close(hFd);
    durableRename(pathTemp, pathFile);
}

// 判断路径是否为普通文件，不是普通文件或不存在都返回 false。
bool fileExists(const fs::path &pathFile) {
    struct stat resStat {};
    if (::stat(pathFile.c_str(), &resStat) != 0) {
        return false;
    }
    return S_ISREG(resStat.st_mode);
}

// 取普通文件大小（字节）；不存在、不是普通文件或 stat 失败即抛 system_error。
uint64_t fileSize(const fs::path &pathFile) {
    struct stat resStat {};
    if (::stat(pathFile.c_str(), &resStat) != 0 || !S_ISREG(resStat.st_mode)) {
        throw std::system_error(errno, std::generic_category(), "读取文件属性失败: " + pathFile.string());
    }
    return static_cast<uint64_t>(resStat.st_size);
}

// 递归累加普通文件大小；不是目录返回 0，遍历出错时返回已累计值。
uint64_t directoryBytes(const fs::path &pathDir) {
    std::error_code resEc;
    if (!fs::is_directory(pathDir, resEc)) {
        return 0;
    }
    uint64_t u64Total = 0;
    for (auto iterEntry = fs::recursive_directory_iterator(
             pathDir, fs::directory_options::skip_permission_denied, resEc);
         iterEntry != fs::recursive_directory_iterator(); iterEntry.increment(resEc)) {
        if (resEc) {
            break;
        }
        std::error_code resFileEc;
        if (iterEntry->is_regular_file(resFileEc) && !resFileEc) {
            u64Total += static_cast<uint64_t>(iterEntry->file_size(resFileEc));
        }
    }
    return u64Total;
}

// 严格版遍历：与 directoryBytes 口径相同，但读状态与遍历失败即抛异常。
//
// - 只有根目录不存在（ENOENT）时返回 0，与"空目录"同义。
uint64_t directoryBytesStrict(const fs::path &pathDir) {
    return directoryBytesStrictForTest(pathDir, {});
}

uint64_t directoryBytesStrictForTest(const fs::path &pathDir,
                                     const std::function<void(const fs::path &)> &fnBeforeStat) {
    // 用已打开的目录 fd 遍历，避免路径被二次解析。
    //
    // - 上传完成路径会 rename/unlink 目录与分片；ENOENT 表示它已不占此目录，
    //   不能把正常清理当成采集失败。
    // - 属性与大小取自同一次 fstatat，避开 status 与 file_size 之间的竞争。
    // - 逐层 openat(O_NOFOLLOW)，防止目录在遍历期间被换成外部符号链接。
    struct DirCloser {
        void operator()(DIR *pDir) const { ::closedir(pDir); }
    };
    const auto fnOpenDirectory = [](int hParent, const fs::path &pathName) {
        return ::openat(hParent, pathName.c_str(),
                        O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    };
    const int hRoot = fnOpenDirectory(AT_FDCWD, pathDir);
    if (hRoot < 0) {
        if (errno == ENOENT) return uint64_t{0};
        throw std::system_error(errno, std::generic_category(),
                                "打开临时目录失败: " + pathDir.string());
    }
    std::function<uint64_t(int, const fs::path &)> fnScan;
    fnScan = [&](int hFd, const fs::path &pathCurrent) -> uint64_t {
        DIR *pRaw = ::fdopendir(hFd);
        if (pRaw == nullptr) {
            const int nError = errno;
            ::close(hFd);
            throw std::system_error(nError, std::generic_category(),
                                    "遍历临时目录失败: " + pathCurrent.string());
        }
        const std::unique_ptr<DIR, DirCloser> upDir(pRaw);
        uint64_t u64Total = 0;
        while (true) {
            errno = 0;
            const dirent *pEntry = ::readdir(upDir.get());
            if (pEntry == nullptr) {
                if (errno != 0 && errno != ENOENT) {
                    throw std::system_error(errno, std::generic_category(),
                                            "遍历临时目录失败: " + pathCurrent.string());
                }
                break;
            }
            if (std::strcmp(pEntry->d_name, ".") == 0 ||
                std::strcmp(pEntry->d_name, "..") == 0) continue;
            const fs::path pathEntry = pathCurrent / pEntry->d_name;
            if (fnBeforeStat) fnBeforeStat(pathEntry);
            struct stat result {};
            if (::fstatat(hFd, pEntry->d_name, &result, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno == ENOENT) continue;
                throw std::system_error(errno, std::generic_category(),
                                        "读取临时文件状态失败: " + pathEntry.string());
            }
            if (S_ISREG(result.st_mode)) {
                u64Total += static_cast<uint64_t>(result.st_size);
            } else if (S_ISDIR(result.st_mode)) {
                const int hChild = fnOpenDirectory(hFd, pEntry->d_name);
                if (hChild < 0) {
                    // 枚举到的子目录已消失/被换成普通文件或链接：不跟随新身份。
                    if (errno == ENOENT || errno == ENOTDIR || errno == ELOOP) continue;
                    throw std::system_error(errno, std::generic_category(),
                                            "打开临时子目录失败: " + pathEntry.string());
                }
                u64Total += fnScan(hChild, pathEntry);
            }
        }
        return u64Total;
    };
    return fnScan(hRoot, pathDir);
}

// 删除文件，忽略错误；不存在的路径也视为成功。
void removeFile(const fs::path &pathFile) {
    std::error_code resEc;
    fs::remove(pathFile, resEc);
}

// 删除文件并在失败时抛 system_error；需要确认清理生效时用这个版本。
void removeFileChecked(const fs::path &pathFile) {
    std::error_code resEc;
    fs::remove(pathFile, resEc);
    if (resEc) {
        throw std::system_error(resEc, "删除文件失败: " + pathFile.string());
    }
}

// 报告二进制是否编译了故障注入支持；未编译时恒为 false。
bool failpointEnabled() {
#ifdef SP_ENABLE_FAILPOINTS
    return true;
#else
    return false;
#endif
}

void failpoint(const char *szName) {
#ifdef SP_ENABLE_FAILPOINTS
    const char *szValue = std::getenv("STORAGE_FAILPOINT");
    if (szValue != nullptr && std::strcmp(szValue, szName) == 0) {
        // 进程直接退出，不跑析构：模拟在特定持久化点崩溃，用于验证恢复路径。
        ::_exit(86);
    }
#else
    (void)szName;
#endif
}

bool failpointTriggered(const char *szName) {
#ifdef SP_ENABLE_FAILPOINTS
    const char *szValue = std::getenv("STORAGE_FAILPOINT");
    return szValue != nullptr && std::strcmp(szValue, szName) == 0;
#else
    (void)szName;
    return false;
#endif
}

// 查询路径所在文件系统的可用量与总容量，单位为字节。
SpaceInfo spaceInfo(const fs::path &pathFile) {
    std::error_code resEc;
    const fs::space_info resInfo = fs::space(pathFile, resEc);
    if (resEc) {
        throw std::system_error(resEc, "查询空间失败: " + pathFile.string());
    }
    return SpaceInfo{static_cast<uint64_t>(resInfo.available), static_cast<uint64_t>(resInfo.capacity)};
}

// 以非阻塞 flock 独占数据目录锁。
//
// - 锁已被占用时抛异常，进程不进入服务状态；两个实例共用一个数据目录会互相破坏。
InstanceLock::InstanceLock(const fs::path &pathFile) {
    m_hFd = ::open(pathFile.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (m_hFd < 0) {
        throwErrno("打开实例锁失败", pathFile);
    }
    if (::flock(m_hFd, LOCK_EX | LOCK_NB) != 0) {
        ::close(m_hFd);
        m_hFd = -1;
        throw std::runtime_error("数据目录已被其他实例占用: " + pathFile.string());
    }
}

InstanceLock::~InstanceLock() {
    if (m_hFd >= 0) {
        ::close(m_hFd);
    }
}

TempFile::TempFile(const fs::path &pathDir, const std::string &strSuffix) : m_pathDir(pathDir) {
    ensureDir(m_pathDir);
    m_pathFile = m_pathDir / (randomId() + strSuffix);
    m_hFd = ::open(m_pathFile.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (m_hFd < 0) {
        throwErrno("创建临时文件失败", m_pathFile);
    }
}

TempFile::~TempFile() {
    if (!m_bCommitted) {
        if (m_hFd >= 0) {
            ::close(m_hFd);
        }
        std::error_code resEc;
        fs::remove(m_pathFile, resEc);
    }
}

void TempFile::writeAll(std::string_view vData) { writeAllFd(m_hFd, vData, m_pathFile); }

void TempFile::sync() {
    if (::fsync(m_hFd) != 0) {
        throwErrno("文件 fsync 失败", m_pathFile);
    }
}

void TempFile::commit(const fs::path &pathFinal) {
    // 先 fsync 内容再 rename：rename 落盘后目标名指向的必须已是完整数据。
    if (::fsync(m_hFd) != 0) {
        throwErrno("文件 fsync 失败", m_pathFile);
    }
    ::close(m_hFd);
    m_hFd = -1;
    ensureDir(pathFinal.parent_path());
    durableRename(m_pathFile, pathFinal);
    m_bCommitted = true;
}

void TempFile::discard() {
    if (m_bCommitted) {
        return;
    }
    if (m_hFd >= 0) {
        ::close(m_hFd);
        m_hFd = -1;
    }
    std::error_code resEc;
    fs::remove(m_pathFile, resEc);
    m_bCommitted = true;
}

// 打开 Blob 文件并取大小；打开失败或不是普通文件一律抛 blobUnavailable。
ReadHandle ReadHandle::open(const fs::path &pathFile) {
    ReadHandle handle;
    handle.m_hFd = ::open(pathFile.c_str(), O_RDONLY | O_CLOEXEC);
    if (handle.m_hFd < 0) {
        throw err::blobUnavailable("无法打开 Blob 文件: " + pathFile.filename().string());
    }
    struct stat resStat {};
    if (::fstat(handle.m_hFd, &resStat) != 0 || !S_ISREG(resStat.st_mode)) {
        ::close(handle.m_hFd);
        handle.m_hFd = -1;
        throw err::blobUnavailable("Blob 文件属性异常: " + pathFile.filename().string());
    }
    handle.m_u64Size = static_cast<uint64_t>(resStat.st_size);
    return handle;
}

ReadHandle::ReadHandle(ReadHandle &&other) noexcept : m_hFd(other.m_hFd), m_u64Size(other.m_u64Size) {
    other.m_hFd = -1;
    other.m_u64Size = 0;
}

ReadHandle &ReadHandle::operator=(ReadHandle &&other) noexcept {
    if (this != &other) {
        if (m_hFd >= 0) {
            ::close(m_hFd);
        }
        m_hFd = other.m_hFd;
        m_u64Size = other.m_u64Size;
        other.m_hFd = -1;
        other.m_u64Size = 0;
    }
    return *this;
}

ReadHandle::~ReadHandle() {
    if (m_hFd >= 0) {
        ::close(m_hFd);
    }
}

// 从指定偏移读满 nSize 字节。
//
// - EINTR 重试；读到 0 字节即抛异常，不把短读当正常结束。
// - 调用方负责保证区间在文件长度内。
void ReadHandle::preadExact(char *pBuffer, size_t nSize, uint64_t u64Offset) const {
    size_t nDone = 0;
    while (nDone < nSize) {
        const ssize_t nRead = ::pread(m_hFd, pBuffer + nDone, nSize - nDone,
                                      static_cast<off_t>(u64Offset + nDone));
        if (nRead < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::system_error(errno, std::generic_category(), "读取 Blob 文件失败");
        }
        if (nRead == 0) {
            throw std::runtime_error("读取 Blob 文件时提前到达文件末尾");
        }
        nDone += static_cast<size_t>(nRead);
    }
}

}  // namespace sp
