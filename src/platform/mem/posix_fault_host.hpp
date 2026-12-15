// SPDX-License-Identifier: GPL-3.0-or-later
// Host (Linux/macOS on arm64) entry point for the MMIO fault path: a SIGSEGV/SIGBUS handler that copies the signal
// context into an ExceptionSlotPool slot, runs handle_mmio_fault() and writes the context back. It exists so the
// whole path (real CPU fault -> decode -> device -> resume) is tested on CI arm64 runners and developer Macs before
// the Horizon entry point (libnx exception handler) is written; both share everything except the context copy.
//
// On other hosts (x86_64) supported() is false and install() fails; the portable core is still tested with
// synthetic contexts there.
#pragma once
#include "mmio_fault.hpp"

namespace ngb::mem::posix {

bool supported();

// Installs the handler for SIGSEGV and SIGBUS. bus, pool and log must outlive uninstall(). One installation per
// process. A fault the core does not handle restores the previous handlers and returns, so the instruction faults
// again and the process dies with the original signal (after the result is recorded in log, if given).
bool install(MmioBus* bus, GuestWindow window, ExceptionSlotPool* pool, FaultLog* log);
void uninstall();

// Result of the last fault the handler saw (for tests).
FaultResult last_result();
uint64_t handled_count();

}  // namespace ngb::mem::posix
