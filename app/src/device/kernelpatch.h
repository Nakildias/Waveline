// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Nakildias <nakildiaspro@gmail.com>
//
// Is Waveline's patched snd-usb-audio the one actually running?
//
// The patch is built by DKMS (or by waveline-kmod on an atomic system) and is
// rebuilt for every new kernel. That rebuild runs inside a package manager's
// hook, needs the network for the kernel.org tarball, and fails whenever a
// patch anchor moved -- and when it fails the stock driver is used, which works
// right up until it does not. On the Elgato Wave:3 that means a capture path
// that delivers pure digital silence after suspend/resume, with every layer of
// the software stack reporting itself healthy. Nothing at the time of the
// failure tells anyone; the installer's warning was printed weeks ago, and the
// package manager's was buried in an upgrade log.
//
// So the running system is asked directly. Every module built outside the
// kernel tree -- ours, from DKMS or waveline-kmod -- taints the kernel with 'O'
// when it loads, and /sys/module/<name>/taint says which flags that module
// contributed. The stock snd-usb-audio contributes none. That answers about the
// module in memory, not a file on disk, which is the question that matters:
// modinfo would happily report a patched file that was never loaded.
//
// Plain C++ and no Qt, so the daemon and the GUI share one answer.

#pragma once

#include <string>

namespace waveline {

enum class KernelPatchState {
    NotExpected,  // no installed profile needs the patch
    Unknown,      // snd-usb-audio is not loaded: no USB audio device plugged in
    Active,       // the loaded snd-usb-audio is ours
    PendingReload,  // ours is installed for this kernel, the stock one is loaded
    Missing,      // nothing installed for the running kernel; stock is loaded
};

struct KernelPatchStatus {
    KernelPatchState state = KernelPatchState::NotExpected;
    std::string kernelRelease;  // uname -r
    // How to fix it on this machine: waveline-kmod on an atomic system, the
    // installer's --kernel-only run everywhere else. Empty when nothing is wrong.
    std::string fixCommand;

    bool problem() const {
        return state == KernelPatchState::PendingReload ||
               state == KernelPatchState::Missing;
    }
    // One sentence, for a log line or a banner. Empty when !problem().
    std::string message() const;
};

// `expected` is DeviceProfile::kernelPatchExpected; an installed DKMS package or
// waveline-kmod counts as expected too. Cheap: a few stat() calls
// and two tiny sysfs reads.
KernelPatchStatus checkKernelPatch(bool expected);

}  // namespace waveline
