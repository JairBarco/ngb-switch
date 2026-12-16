// SPDX-License-Identifier: GPL-3.0-or-later
// NTSTATUS values and kernel constants the shim returns or accepts. Values are the public NT/Xbox ones (nxdk
// lib/xboxkrnl/xboxkrnl.h and ntstatus.h, CC0-1.0, XboxDev/nxdk@848bc0e9b4cf; Windows DDK documentation); written out
// here, not copied.
#pragma once
#include <cstdint>

namespace ngb::kshim {

using NTSTATUS = uint32_t;  // kept unsigned in the shim; NT_SUCCESS tests the sign bit
inline constexpr bool nt_success(NTSTATUS s) { return (s & 0x80000000u) == 0; }

namespace st {
constexpr NTSTATUS SUCCESS = 0x00000000;
constexpr NTSTATUS WAIT_0 = 0x00000000;
constexpr NTSTATUS ABANDONED_WAIT_0 = 0x00000080;
constexpr NTSTATUS USER_APC = 0x000000C0;
constexpr NTSTATUS ALERTED = 0x00000101;
constexpr NTSTATUS TIMEOUT = 0x00000102;
constexpr NTSTATUS PENDING = 0x00000103;
constexpr NTSTATUS BUFFER_OVERFLOW = 0x80000005;
constexpr NTSTATUS NO_MORE_FILES = 0x80000006;
constexpr NTSTATUS UNSUCCESSFUL = 0xC0000001;
constexpr NTSTATUS NOT_IMPLEMENTED = 0xC0000002;
constexpr NTSTATUS INVALID_INFO_CLASS = 0xC0000003;
constexpr NTSTATUS INFO_LENGTH_MISMATCH = 0xC0000004;
constexpr NTSTATUS ACCESS_VIOLATION = 0xC0000005;
constexpr NTSTATUS INVALID_HANDLE = 0xC0000008;
constexpr NTSTATUS INVALID_PARAMETER = 0xC000000D;
constexpr NTSTATUS NO_SUCH_FILE = 0xC000000F;
constexpr NTSTATUS END_OF_FILE = 0xC0000011;
constexpr NTSTATUS CANCELLED = 0xC0000120;
constexpr NTSTATUS NO_MEMORY = 0xC0000017;
constexpr NTSTATUS CONFLICTING_ADDRESSES = 0xC0000018;
constexpr NTSTATUS UNABLE_TO_FREE_VM = 0xC000001A;
constexpr NTSTATUS ACCESS_DENIED = 0xC0000022;
constexpr NTSTATUS BUFFER_TOO_SMALL = 0xC0000023;
constexpr NTSTATUS INVALID_DEVICE_REQUEST = 0xC0000010;
constexpr NTSTATUS OBJECT_TYPE_MISMATCH = 0xC0000024;
constexpr NTSTATUS OBJECT_NAME_INVALID = 0xC0000033;
constexpr NTSTATUS OBJECT_NAME_NOT_FOUND = 0xC0000034;
constexpr NTSTATUS OBJECT_NAME_COLLISION = 0xC0000035;
constexpr NTSTATUS OBJECT_PATH_NOT_FOUND = 0xC000003A;
constexpr NTSTATUS SEMAPHORE_LIMIT_EXCEEDED = 0xC0000047;
constexpr NTSTATUS INVALID_PAGE_PROTECTION = 0xC0000045;
constexpr NTSTATUS MUTANT_NOT_OWNED = 0xC0000046;
constexpr NTSTATUS DELETE_PENDING = 0xC0000056;
constexpr NTSTATUS INSUFFICIENT_RESOURCES = 0xC000009A;
constexpr NTSTATUS MEMORY_NOT_ALLOCATED = 0xC00000A0;
constexpr NTSTATUS MEDIA_WRITE_PROTECTED = 0xC00000A2;
constexpr NTSTATUS FILE_IS_A_DIRECTORY = 0xC00000BA;
constexpr NTSTATUS NOT_SUPPORTED = 0xC00000BB;
constexpr NTSTATUS INTERNAL_ERROR = 0xC00000E5;
constexpr NTSTATUS INVALID_PARAMETER_MIX = 0xC0000030;
constexpr NTSTATUS DIRECTORY_NOT_EMPTY = 0xC0000101;
constexpr NTSTATUS NOT_A_DIRECTORY = 0xC0000103;
constexpr NTSTATUS CANNOT_DELETE = 0xC0000121;
constexpr NTSTATUS DISK_FULL = 0xC000007F;
constexpr NTSTATUS OBJECT_NAME_EXISTS = 0x40000000;
}  // namespace st

// Page protection (nxdk xboxkrnl.h; PAGE_NOCACHE/WRITECOMBINE are the Xbox-relevant modifiers).
namespace prot {
constexpr uint32_t NOACCESS = 0x01, READONLY = 0x02, READWRITE = 0x04, WRITECOPY = 0x08, EXECUTE = 0x10,
                   EXECUTE_READ = 0x20, EXECUTE_READWRITE = 0x40, EXECUTE_WRITECOPY = 0x80, GUARD = 0x100,
                   NOCACHE = 0x200, WRITECOMBINE = 0x400;
constexpr uint32_t BASE_MASK = 0xFF, MODIFIER_MASK = GUARD | NOCACHE | WRITECOMBINE;
}  // namespace prot

namespace mem {
constexpr uint32_t COMMIT = 0x1000, RESERVE = 0x2000, DECOMMIT = 0x4000, RELEASE = 0x8000, FREE = 0x10000,
                   PRIVATE = 0x20000, RESET = 0x80000, TOP_DOWN = 0x100000, NOZERO = 0x800000, IMAGE = 0x1000000;
}  // namespace mem

// File access, share, disposition, options and information values (NT).
namespace fa {
constexpr uint32_t READ_DATA = 0x1, WRITE_DATA = 0x2, APPEND_DATA = 0x4, READ_EA = 0x8, WRITE_EA = 0x10,
                   EXECUTE = 0x20, READ_ATTRIBUTES = 0x80, WRITE_ATTRIBUTES = 0x100, DELETE = 0x10000,
                   SYNCHRONIZE = 0x100000, GENERIC_ALL = 0x10000000, GENERIC_EXECUTE = 0x20000000,
                   GENERIC_WRITE = 0x40000000, GENERIC_READ = 0x80000000;
constexpr uint32_t SUPERSEDE = 0, OPEN = 1, CREATE = 2, OPEN_IF = 3, OVERWRITE = 4, OVERWRITE_IF = 5;
constexpr uint32_t DIRECTORY_FILE = 0x1, SYNCHRONOUS_IO_ALERT = 0x10, SYNCHRONOUS_IO_NONALERT = 0x20,
                   NON_DIRECTORY_FILE = 0x40, DELETE_ON_CLOSE = 0x1000;
// IO_STATUS_BLOCK.Information after a create.
constexpr uint32_t SUPERSEDED = 0, OPENED = 1, CREATED = 2, OVERWRITTEN = 3, EXISTS = 4, DOES_NOT_EXIST = 5;
constexpr uint32_t ATTRIBUTE_READONLY = 0x1, ATTRIBUTE_DIRECTORY = 0x10, ATTRIBUTE_NORMAL = 0x80;
}  // namespace fa

// Dispatcher object types (DISPATCHER_HEADER.Type), NT numbering.
namespace dobj {
constexpr uint8_t EventNotification = 0, EventSynchronization = 1, Mutant = 2, Process = 3, Queue = 4,
                  Semaphore = 5, Thread = 6, TimerNotification = 8, TimerSynchronization = 9;
}  // namespace dobj

}  // namespace ngb::kshim
