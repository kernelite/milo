// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#include "fs/Vfs.hpp"
#include "fs/tmpfs/tmpfs.hpp"

#include <snitch/snitch.hpp>

TEST_CASE("cgroup2: tmpfs-backed hierarchy supports unified control files and slice mkdir",
          "[fs][cgroup2]") {
    Kernel::FS::Superblock* sb = nullptr;
    REQUIRE(Kernel::FS::tmpfs_create_sb(&sb) == Kernel::FS::kOk);
    REQUIRE(sb != nullptr);

    auto* const root = sb->get_root();
    REQUIRE(root != nullptr);
    auto* const root_inode = root->get_inode();
    REQUIRE(root_inode != nullptr);

    static constexpr const char* kControlFiles[] = {
        "cgroup.controllers",
        "cgroup.subtree_control",
        "cgroup.procs",
        "cgroup.threads",
    };

    for (const char* name : kControlFiles) {
        size_t len = 0U;
        while (name[len] != '\0') {
            ++len;
        }
        auto* const dentry =
            Kernel::FS::vfs_alloc_dentry(sb, root, Kernel::FS::StringView(name, len));
        REQUIRE(dentry != nullptr);
        CHECK(root_inode->create(dentry, Kernel::FS::kModeReg | 0644U) == Kernel::FS::kOk);
        root->attach_child(dentry);
    }

    auto* const slice_dentry =
        Kernel::FS::vfs_alloc_dentry(sb, root, Kernel::FS::StringView("system.slice"));
    REQUIRE(slice_dentry != nullptr);
    CHECK(root_inode->mkdir(slice_dentry, 0755U) == Kernel::FS::kOk);
    root->attach_child(slice_dentry);
    CHECK(root->get_first_child() != nullptr);

    root->release();
    Kernel::FS::vfs_free_superblock(sb);
}
