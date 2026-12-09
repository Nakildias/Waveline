// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Nakildias <nakildiaspro@gmail.com>

#include "device/kernelpatch.h"

#include <sys/stat.h>
#include <sys/utsname.h>

#include <fstream>
#include <string>

namespace waveline {

namespace {

bool exists(const std::string &path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0;
}

// Where install.sh and waveline-kmod put the module. DKMS honours
// DEST_MODULE_LOCATION only on some distributions and writes updates/dkms on
// the rest; Debian derivatives use extra/. Compressed or not, depending on the
// distribution's module compression.
bool installedFor(const std::string &krel) {
    static const char *const kDirs[] = {"/updates/dkms/", "/extra/", "/updates/"};
    static const char *const kExts[] = {".ko", ".ko.zst", ".ko.xz", ".ko.gz"};
    for (const char *root : {"/usr/lib/modules/", "/lib/modules/"})
        for (const char *dir : kDirs)
            for (const char *ext : kExts)
                if (exists(root + krel + dir + "snd-usb-audio" + ext)) return true;
    return exists("/var/lib/waveline/modules/" + krel + "/snd-usb-audio.ko");
}

}  // namespace

KernelPatchStatus checkKernelPatch(bool expected) {
    KernelPatchStatus s;
    // A registered package means the patch was meant to be there, even when
    // profile.conf predates the key that says so. It is also exactly the state
    // a failed rebuild leaves behind: DKMS "added", nothing built.
    const bool atomic = exists("/var/lib/waveline/bin/waveline-kmod");
    if (!expected && !atomic && !exists("/usr/src/snd-usb-audio-waveline-1.0"))
        return s;

    struct utsname u{};
    if (::uname(&u) == 0) s.kernelRelease = u.release;

    if (!exists("/sys/module/snd_usb_audio")) {
        s.state = KernelPatchState::Unknown;
        return s;
    }
    std::string taint;
    {
        std::ifstream in("/sys/module/snd_usb_audio/taint");
        std::getline(in, taint);
    }
    if (taint.find('O') != std::string::npos) {
        s.state = KernelPatchState::Active;
        return s;
    }

    s.state = installedFor(s.kernelRelease) ? KernelPatchState::PendingReload
                                            : KernelPatchState::Missing;
    if (s.state == KernelPatchState::PendingReload)
        s.fixCommand = atomic ? "sudo waveline-kmod load" : "reboot";
    else
        s.fixCommand = atomic ? "sudo waveline-kmod rebuild"
                              : "sudo ./install.sh --kernel-only";
    return s;
}

std::string KernelPatchStatus::message() const {
    switch (state) {
    case KernelPatchState::Missing:
        return "Waveline's kernel patch is not installed for kernel " +
               kernelRelease +
               " (most likely its automatic rebuild failed after a kernel "
               "update), so the stock snd-usb-audio driver is in use. The "
               "microphone can go silent after suspend until it is unplugged. "
               "Fix: " + fixCommand +
               (fixCommand.rfind("sudo ./install.sh", 0) == 0
                    ? " (from the Waveline folder)" : "");
    case KernelPatchState::PendingReload:
        return "Waveline's kernel patch is installed for kernel " +
               kernelRelease +
               " but the stock snd-usb-audio driver is still loaded. The "
               "microphone can go silent after suspend until it is unplugged. "
               "Fix: " + fixCommand;
    default:
        return {};
    }
}

}  // namespace waveline
