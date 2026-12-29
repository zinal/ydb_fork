#include <ydb/library/pdisk_io/filesystem_ops.h>
#include <ydb/library/pdisk_io/filesystem_ops_mock.h>
#include <ydb/library/pdisk_io/fileset_lock.h>

#include <library/cpp/testing/unittest/registar.h>

#include <util/folder/dirut.h>
#include <util/folder/path.h>
#include <util/system/fs.h>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

using namespace NKikimr::NPDisk;

Y_UNIT_TEST_SUITE(TFilesystemOpsTest) {
    Y_UNIT_TEST(LinuxSyncReportsErrors) {
        int fd = -1;
        UNIT_ASSERT_VALUES_EQUAL(DefaultFilesystemOps().Open("/proc/self/mountinfo", O_RDONLY, 0, fd), 0);
        int err = DefaultFilesystemOps().Fsync(fd);
        UNIT_ASSERT(err == 0 || err == EINVAL || err == EROFS || err == EIO);
        DefaultFilesystemOps().Close(fd);
    }

    Y_UNIT_TEST(MockCrashDropsUnsyncedFiles) {
        TMockFilesystemOps ops;
        ops.Mkdir("/fs", 0700);
        int fd = -1;
        UNIT_ASSERT_VALUES_EQUAL(ops.Open("/fs/chunk", O_CREAT | O_RDWR, 0600, fd), 0);
        UNIT_ASSERT_VALUES_EQUAL(ops.Fallocate(fd, 4096), 0);
        ops.Crash();
        struct stat st;
        UNIT_ASSERT_VALUES_EQUAL(ops.Stat("/fs/chunk", st), ENOENT);
    }

    Y_UNIT_TEST(MockSyncFailureDoesNotLookDurable) {
        TMockFilesystemOps ops;
        ops.Mkdir("/fs", 0700);
        int fd = -1;
        UNIT_ASSERT_VALUES_EQUAL(ops.Open("/fs/chunk", O_CREAT | O_RDWR, 0600, fd), 0);
        UNIT_ASSERT_VALUES_EQUAL(ops.Fallocate(fd, 4096), 0);
        ops.FailNext["fsync"] = EROFS;
        UNIT_ASSERT_VALUES_EQUAL(ops.Fsync(fd), EROFS);
        ops.Crash();
        struct stat st;
        UNIT_ASSERT_VALUES_EQUAL(ops.Stat("/fs/chunk", st), ENOENT);
    }

    Y_UNIT_TEST(MockCapacity) {
        TMockFilesystemOps ops;
        ops.SetFreeBytes(1024);
        ops.Mkdir("/fs", 0700);
        int fd = -1;
        UNIT_ASSERT_VALUES_EQUAL(ops.Open("/fs/chunk", O_CREAT | O_RDWR, 0600, fd), 0);
        UNIT_ASSERT_VALUES_EQUAL(ops.Fallocate(fd, 4096), ENOSPC);
    }

    Y_UNIT_TEST(DirectoryLockSurvivesNestedAcquire) {
        TString dir = "./fileset-lock-ut";
        NFs::RemoveRecursive(dir);
        MakeDirIfNotExist(dir.c_str(), 0700);

        TString error;
        UNIT_ASSERT(TFileSetDirectoryLock::Acquire(dir, error));
        UNIT_ASSERT(TFileSetDirectoryLock::IsHeld(dir));
        UNIT_ASSERT(TFileSetDirectoryLock::Acquire(dir, error));

        int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        UNIT_ASSERT(fd >= 0);
        UNIT_ASSERT(::flock(fd, LOCK_EX | LOCK_NB) != 0);
        ::close(fd);

        TFileSetDirectoryLock::Release(dir);
        UNIT_ASSERT(TFileSetDirectoryLock::IsHeld(dir));
        TFileSetDirectoryLock::Release(dir);
        UNIT_ASSERT(!TFileSetDirectoryLock::IsHeld(dir));

        fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        UNIT_ASSERT(fd >= 0);
        UNIT_ASSERT_VALUES_EQUAL(::flock(fd, LOCK_EX | LOCK_NB), 0);
        ::flock(fd, LOCK_UN);
        ::close(fd);
        NFs::RemoveRecursive(dir);
    }
}
