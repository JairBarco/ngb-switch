// SPDX-License-Identifier: GPL-3.0-or-later
// Rtl* helpers, Interlocked* and Exf*List on guest memory, the printf family and status/time conversions.
#include "kshim_test.hpp"

using namespace kt;

TEST(RtlInitAnsiString_and_RtlInitUnicodeString) {
    Env e;
    Kernel& k = e.k;
    const uint32_t s = e.buf(8), src = e.cstr("D:\\default.xbe");
    k.RtlInitAnsiString(s, src);
    CHECK(k.mem.rd16(s) == 14 && k.mem.rd16(s + 2) == 15 && k.mem.rd32(s + 4) == src);
    k.RtlInitAnsiString(s, 0);
    CHECK(k.mem.rd16(s) == 0 && k.mem.rd32(s + 4) == 0);
    const uint32_t w = e.wstr(u"Ninja");
    k.RtlInitUnicodeString(s, w);
    CHECK(k.mem.rd16(s) == 10 && k.mem.rd16(s + 2) == 12 && k.mem.rd32(s + 4) == w);
    k.RtlInitUnicodeString(s, 0);
    CHECK(k.mem.rd16(s + 2) == 0);
}

TEST(RtlAnsiStringToUnicodeString_and_back) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = e.ansi("Caf\xE9"), u = e.buf(8);
    CHECK(k.RtlAnsiStringToUnicodeString(u, a, 1) == st::SUCCESS);  // allocate
    CHECK(k.read_unicode(u) == u"Caf\u00E9");
    CHECK(k.mem.rd16(u + 2) == 10);
    const uint32_t back = e.buf(8);
    CHECK(k.RtlUnicodeStringToAnsiString(back, u, 1) == st::SUCCESS);
    CHECK(e.ansi_text(back) == "Caf\xE9");
    const uint32_t big = e.unicode(u"\u4E2D!");  // outside Latin-1 becomes '?'
    CHECK(k.RtlUnicodeStringToAnsiString(back, big, 0) == st::SUCCESS);
    CHECK(e.ansi_text(back) == "?!");
    const uint32_t small = e.empty_string(4);
    CHECK(k.RtlAnsiStringToUnicodeString(small, a, 0) == st::BUFFER_OVERFLOW);
    CHECK(k.RtlUnicodeStringToAnsiString(e.empty_string(1), u, 0) == st::BUFFER_OVERFLOW);
    k.RtlFreeUnicodeString(u);
    k.RtlFreeAnsiString(back);
    CHECK(k.mem.rd32(u + 4) == 0);
    CHECK(k.pool.check() == 0);
}

TEST(RtlAppend_family) {
    Env e;
    Kernel& k = e.k;
    const uint32_t d = e.ansi("abc", 8);
    CHECK(k.RtlAppendStringToString(d, e.ansi("def")) == st::SUCCESS);
    CHECK(e.ansi_text(d) == "abcdef");
    CHECK(k.RtlAppendStringToString(d, e.ansi("ghijkl")) == st::BUFFER_TOO_SMALL);
    const uint32_t u = e.unicode(u"ab", 12);
    CHECK(k.RtlAppendUnicodeStringToString(u, e.unicode(u"cd")) == st::SUCCESS);
    CHECK(k.read_unicode(u) == u"abcd");
    CHECK(k.RtlAppendUnicodeToString(u, e.wstr(u"ef")) == st::SUCCESS);
    CHECK(k.read_unicode(u) == u"abcdef");
    CHECK(k.RtlAppendUnicodeToString(u, e.wstr(u"toolong")) == st::BUFFER_TOO_SMALL);
    CHECK(k.RtlAppendUnicodeToString(u, 0) == st::SUCCESS);
    CHECK(k.RtlAppendUnicodeStringToString(u, e.unicode(u"xxxxxxxx")) == st::BUFFER_TOO_SMALL);
}

TEST(RtlCharToInteger_and_RtlUnicodeStringToInteger) {
    Env e;
    Kernel& k = e.k;
    const uint32_t v = e.buf(4);
    CHECK(k.RtlCharToInteger(e.cstr("  1234"), 0, v) == st::SUCCESS && k.mem.rd32(v) == 1234);
    CHECK(k.RtlCharToInteger(e.cstr("-42"), 10, v) == st::SUCCESS && k.mem.rd32(v) == static_cast<uint32_t>(-42));
    CHECK(k.RtlCharToInteger(e.cstr("0x1F"), 0, v) == st::SUCCESS && k.mem.rd32(v) == 31);
    CHECK(k.RtlCharToInteger(e.cstr("0b101"), 0, v) == st::SUCCESS && k.mem.rd32(v) == 5);
    CHECK(k.RtlCharToInteger(e.cstr("777"), 8, v) == st::SUCCESS && k.mem.rd32(v) == 511);
    CHECK(k.RtlCharToInteger(e.cstr("ff"), 16, v) == st::SUCCESS && k.mem.rd32(v) == 255);
    CHECK(k.RtlCharToInteger(e.cstr("12z"), 10, v) == st::SUCCESS && k.mem.rd32(v) == 12);
    CHECK(k.RtlCharToInteger(e.cstr("1"), 7, v) == st::INVALID_PARAMETER);
    CHECK(k.RtlUnicodeStringToInteger(e.unicode(u"+99"), 0, v) == st::SUCCESS && k.mem.rd32(v) == 99);
}

TEST(RtlIntegerToChar_and_RtlIntegerToUnicodeString) {
    Env e;
    Kernel& k = e.k;
    const uint32_t out = e.buf(16);
    CHECK(k.RtlIntegerToChar(255, 16, 16, out) == st::SUCCESS);
    CHECK(k.mem.read_cstr(out) == "FF");
    CHECK(k.RtlIntegerToChar(5, 2, 16, out) == st::SUCCESS);
    CHECK(k.mem.read_cstr(out) == "101");
    CHECK(k.RtlIntegerToChar(123456, 0, 3, out) == st::BUFFER_OVERFLOW);
    CHECK(k.RtlIntegerToChar(1, 3, 16, out) == st::INVALID_PARAMETER);
    const uint32_t u = e.empty_string(16);
    CHECK(k.RtlIntegerToUnicodeString(4096, 10, u) == st::SUCCESS);
    CHECK(k.read_unicode(u) == u"4096");
    CHECK(k.RtlIntegerToUnicodeString(123456789, 10, e.empty_string(4)) == st::BUFFER_OVERFLOW);
}

TEST(RtlCompareMemory_and_Ulong) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = e.cstr("abcdefgh"), b = e.cstr("abcdXfgh");
    CHECK(k.RtlCompareMemory(a, b, 8) == 4);
    CHECK(k.RtlCompareMemory(a, a, 8) == 8);
    const uint32_t m = e.buf(16);
    k.RtlFillMemoryUlong(m, 16, 0xA5A5A5A5);
    k.mem.wr32(m + 12, 0);
    CHECK(k.RtlCompareMemoryUlong(m, 16, 0xA5A5A5A5) == 12);
    CHECK(k.RtlCompareMemoryUlong(m, 7, 0xA5A5A5A5) == 4);
}

TEST(RtlCompareString_RtlEqualString_and_unicode_variants) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = e.ansi("Hello"), b = e.ansi("hello"), c = e.ansi("Help");
    CHECK(k.RtlCompareString(a, b, 0) < 0);
    CHECK(k.RtlCompareString(a, b, 1) == 0);
    CHECK(k.RtlEqualString(a, b, 1) == 1);
    CHECK(k.RtlEqualString(a, b, 0) == 0);
    CHECK(k.RtlCompareString(a, c, 1) < 0);
    CHECK(k.RtlEqualString(a, c, 1) == 0);
    const uint32_t ua = e.unicode(u"\u00C9t\u00E9"), ub = e.unicode(u"\u00E9T\u00C9");
    CHECK(k.RtlEqualUnicodeString(ua, ub, 1) == 1);
    CHECK(k.RtlEqualUnicodeString(ua, ub, 0) == 0);
    CHECK(k.RtlCompareUnicodeString(e.unicode(u"ab"), e.unicode(u"abc"), 0) < 0);
}

TEST(RtlCopyString_RtlCopyUnicodeString_RtlUpperString) {
    Env e;
    Kernel& k = e.k;
    const uint32_t d = e.empty_string(4);
    k.RtlCopyString(d, e.ansi("truncate"));
    CHECK(e.ansi_text(d) == "trun");
    k.RtlCopyString(d, 0);
    CHECK(k.mem.rd16(d) == 0);
    const uint32_t u = e.empty_string(8);
    k.RtlCopyUnicodeString(u, e.unicode(u"wide!"));
    CHECK(k.read_unicode(u) == u"wide");
    k.RtlCopyUnicodeString(u, 0);
    CHECK(k.mem.rd16(u) == 0);
    const uint32_t up = e.empty_string(16);
    k.RtlUpperString(up, e.ansi("mixed Case 1"));
    CHECK(e.ansi_text(up) == "MIXED CASE 1");
}

TEST(RtlCreateUnicodeString_and_case_conversion) {
    Env e;
    Kernel& k = e.k;
    const uint32_t u = e.buf(8);
    CHECK(k.RtlCreateUnicodeString(u, e.wstr(u"Gaiden")) == 1);
    CHECK(k.read_unicode(u) == u"Gaiden");
    CHECK(k.mem.rd16(u + 2) == 14);
    const uint32_t up = e.buf(8);
    CHECK(k.RtlUpcaseUnicodeString(up, u, 1) == st::SUCCESS);
    CHECK(k.read_unicode(up) == u"GAIDEN");
    const uint32_t dn = e.buf(8);
    CHECK(k.RtlDowncaseUnicodeString(dn, up, 1) == st::SUCCESS);
    CHECK(k.read_unicode(dn) == u"gaiden");
    CHECK(k.RtlUpcaseUnicodeString(e.empty_string(2), u, 0) == st::BUFFER_OVERFLOW);
    CHECK(k.RtlUpcaseUnicodeChar(u'\u00E9') == u'\u00C9');
    CHECK(k.RtlUpcaseUnicodeChar(u'\u00FF') == 0x178);
    CHECK(k.RtlDowncaseUnicodeChar(0x178) == 0xFF);
    CHECK(k.RtlDowncaseUnicodeChar(u'Z') == u'z');
    CHECK(k.RtlUpcaseUnicodeChar(u'\u00F7') == u'\u00F7');  // division sign has no case
    CHECK(k.RtlUpperChar('q') == 'Q');
    CHECK(k.RtlLowerChar('Q') == 'q');
    CHECK(k.RtlUpperChar('1') == '1');
    k.RtlFreeUnicodeString(u);
    k.RtlFreeUnicodeString(up);
    k.RtlFreeUnicodeString(dn);
    CHECK(k.pool.check() == 0);
}

TEST(memory_helpers_and_byte_swaps) {
    Env e;
    Kernel& k = e.k;
    const uint32_t m = e.buf(32);
    k.RtlFillMemory(m, 8, 0x7E);
    CHECK(k.mem.rd32(m + 4) == 0x7E7E7E7E);
    k.RtlMoveMemory(m + 2, m, 8);  // overlapping
    k.RtlZeroMemory(m, 2);
    CHECK(k.mem.rd16(m) == 0 && k.mem.rd8(m + 9) == 0x7E);
    k.RtlFillMemoryUlong(m, 10, 0x01020304);  // only whole ULONGs
    CHECK(k.mem.rd32(m + 4) == 0x01020304 && k.mem.rd8(m + 8) == 0x7E);
    CHECK(k.RtlUlongByteSwap(0x11223344) == 0x44332211);
    CHECK(k.RtlUshortByteSwap(0xABCD) == 0xCDAB);
}

TEST(multibyte_unicode_conversions) {
    Env e;
    Kernel& k = e.k;
    const uint32_t out = e.buf(4), ubuf = e.buf(16), mb = e.cstr("xyz");
    CHECK(k.RtlMultiByteToUnicodeN(ubuf, 16, out, mb, 3) == st::SUCCESS);
    CHECK(k.mem.rd32(out) == 6 && k.mem.rd16(ubuf + 4) == 'z');
    CHECK(k.RtlMultiByteToUnicodeN(ubuf, 4, out, mb, 3) == st::SUCCESS);
    CHECK(k.mem.rd32(out) == 4);
    CHECK(k.RtlMultiByteToUnicodeSize(out, mb, 3) == st::SUCCESS && k.mem.rd32(out) == 6);
    const uint32_t w = e.wstr(u"aB\u0100"), mbo = e.buf(8);
    CHECK(k.RtlUnicodeToMultiByteN(mbo, 8, out, w, 6) == st::SUCCESS);
    CHECK(k.mem.rd32(out) == 3 && k.mem.rd8(mbo + 1) == 'B' && k.mem.rd8(mbo + 2) == '?');
    CHECK(k.RtlUpcaseUnicodeToMultiByteN(mbo, 2, out, w, 6) == st::SUCCESS);
    CHECK(k.mem.rd32(out) == 2 && k.mem.rd8(mbo) == 'A');
    CHECK(k.RtlUnicodeToMultiByteSize(out, w, 6) == st::SUCCESS && k.mem.rd32(out) == 3);
}

TEST(large_integer_helpers) {
    Env e;
    Kernel& k = e.k;
    CHECK(k.RtlExtendedIntegerMultiply(-3, 7) == static_cast<uint64_t>(-21));
    CHECK(k.RtlExtendedIntegerMultiply(0x100000000ll, 0x10) == 0x1000000000ull);
    const uint32_t rem = e.buf(4);
    CHECK(k.RtlExtendedLargeIntegerDivide(1000000007ull, 10, rem) == 100000000ull);
    CHECK(k.mem.rd32(rem) == 7);
    CHECK(k.RtlExtendedLargeIntegerDivide(5, 0, rem) == 0);
    CHECK(e.saw("division by zero"));
    // Magic divide by 10: magic = ceil(2^67 / 10) = 0xCCCCCCCCCCCCCCCD, shift 3.
    CHECK(k.RtlExtendedMagicDivide(1234567, 0xCCCCCCCCCCCCCCCDull, 3) == 123456);
    CHECK(k.RtlExtendedMagicDivide(-1234567, 0xCCCCCCCCCCCCCCCDull, 3) == static_cast<uint64_t>(-123456));
    CHECK(k.ExInterlockedAddLargeInteger(e.buf(8), 5, 0) == 0);
    const uint32_t li = e.buf(8);
    k.mem.wr64(li, 0xFFFFFFFFull);
    CHECK(k.ExInterlockedAddLargeInteger(li, 1, 0) == 0xFFFFFFFFull);
    CHECK(k.mem.rd64(li) == 0x100000000ull);
    k.ExInterlockedAddLargeStatistic(li, 2);
    CHECK(k.mem.rd64(li) == 0x100000002ull);
    const uint32_t ex = e.buf(8), cmp = e.buf(8);
    k.mem.wr64(ex, 77);
    k.mem.wr64(cmp, 0x100000002ull);
    CHECK(k.ExInterlockedCompareExchange64(li, ex, cmp) == 0x100000002ull);
    CHECK(k.mem.rd64(li) == 77);
    CHECK(k.ExInterlockedCompareExchange64(li, ex, cmp) == 77);  // comparand mismatch: unchanged
}

TEST(interlocked_operations) {
    Env e;
    Kernel& k = e.k;
    const uint32_t v = e.buf(4);
    k.mem.wr32(v, 10);
    CHECK(k.InterlockedIncrement(v) == 11);
    CHECK(k.InterlockedDecrement(v) == 10);
    CHECK(k.InterlockedExchange(v, 3) == 10 && k.mem.rd32(v) == 3);
    CHECK(k.InterlockedExchangeAdd(v, 4) == 3 && k.mem.rd32(v) == 7);
    CHECK(k.InterlockedCompareExchange(v, 9, 7) == 7 && k.mem.rd32(v) == 9);
    CHECK(k.InterlockedCompareExchange(v, 1, 7) == 9 && k.mem.rd32(v) == 9);
}

TEST(singly_linked_lists) {
    Env e;
    Kernel& k = e.k;
    const uint32_t head = e.buf(8), a = e.buf(4), b = e.buf(4);
    CHECK(k.InterlockedPushEntrySList(head, a) == 0);
    CHECK(k.InterlockedPushEntrySList(head, b) == a);
    CHECK(k.mem.rd16(head + 4) == 2);  // depth
    CHECK(k.InterlockedPopEntrySList(head) == b);
    CHECK(k.InterlockedFlushSList(head) == a);
    CHECK(k.InterlockedPopEntrySList(head) == 0);
    CHECK(k.mem.rd16(head + 4) == 0);
}

TEST(doubly_linked_lists) {
    Env e;
    Kernel& k = e.k;
    const uint32_t head = e.buf(8), a = e.buf(8), b = e.buf(8), c = e.buf(8);
    k.mem.wr32(head, head);
    k.mem.wr32(head + 4, head);
    CHECK(k.ExfInterlockedInsertTailList(head, a) == 0);  // was empty
    CHECK(k.ExfInterlockedInsertTailList(head, b) == a);
    CHECK(k.ExfInterlockedInsertHeadList(head, c) == a);
    // order: c, a, b
    CHECK(k.mem.rd32(head) == c && k.mem.rd32(head + 4) == b);
    CHECK(k.mem.rd32(c) == a && k.mem.rd32(a + 4) == c && k.mem.rd32(b) == head);
    CHECK(k.ExfInterlockedRemoveHeadList(head) == c);
    CHECK(k.ExfInterlockedRemoveHeadList(head) == a);
    CHECK(k.ExfInterlockedRemoveHeadList(head) == b);
    CHECK(k.ExfInterlockedRemoveHeadList(head) == 0);
    CHECK(k.mem.rd32(head) == head && k.mem.rd32(head + 4) == head);
}

TEST(RtlNtStatusToDosError_table) {
    Env e;
    Kernel& k = e.k;
    CHECK(k.RtlNtStatusToDosError(st::SUCCESS) == 0);
    CHECK(k.RtlNtStatusToDosError(st::OBJECT_NAME_NOT_FOUND) == 2);
    CHECK(k.RtlNtStatusToDosError(st::OBJECT_PATH_NOT_FOUND) == 3);
    CHECK(k.RtlNtStatusToDosError(st::ACCESS_DENIED) == 5);
    CHECK(k.RtlNtStatusToDosError(st::NO_MORE_FILES) == 18);
    CHECK(k.RtlNtStatusToDosError(st::END_OF_FILE) == 38);
    CHECK(k.RtlNtStatusToDosError(st::OBJECT_NAME_COLLISION) == 183);
    CHECK(k.RtlNtStatusToDosError(st::DISK_FULL) == 112);
    CHECK(k.RtlNtStatusToDosError(0xC0070020) == 0x20);  // FACILITY_WIN32
    CHECK(k.RtlNtStatusToDosError(0xC0DEC0DE) == 317);
}

TEST(RtlTimeToTimeFields_and_RtlTimeFieldsToTime) {
    Env e;
    Kernel& k = e.k;
    const uint32_t t = e.buf(8), f = e.buf(16);
    k.mem.wr64(t, 127490112000000000ull + 10000ull * (3600000ull * 13 + 60000 * 7 + 9000 + 321));
    k.RtlTimeToTimeFields(t, f);
    CHECK(k.mem.rd16(f) == 2005 && k.mem.rd16(f + 2) == 1 && k.mem.rd16(f + 4) == 1);
    CHECK(k.mem.rd16(f + 6) == 13 && k.mem.rd16(f + 8) == 7 && k.mem.rd16(f + 10) == 9 && k.mem.rd16(f + 12) == 321);
    CHECK(k.mem.rd16(f + 14) == 6);  // 2005-01-01 was a Saturday
    const uint32_t t2 = e.buf(8);
    CHECK(k.RtlTimeFieldsToTime(f, t2) == 1);
    CHECK(k.mem.rd64(t2) == k.mem.rd64(t));
    // Epoch and a leap day.
    k.mem.wr64(t, 0);
    k.RtlTimeToTimeFields(t, f);
    CHECK(k.mem.rd16(f) == 1601 && k.mem.rd16(f + 2) == 1 && k.mem.rd16(f + 4) == 1 && k.mem.rd16(f + 14) == 1);
    const uint16_t leap[7] = {2004, 2, 29, 0, 0, 0, 0};
    for (int i = 0; i < 7; ++i) k.mem.wr16(f + 2 * i, leap[i]);
    CHECK(k.RtlTimeFieldsToTime(f, t2) == 1);
    k.RtlTimeToTimeFields(t2, f);
    CHECK(k.mem.rd16(f + 2) == 2 && k.mem.rd16(f + 4) == 29 && k.mem.rd16(f + 14) == 0);  // Sunday
    k.mem.wr16(f, 2005);  // 2005-02-29 does not exist
    CHECK(k.RtlTimeFieldsToTime(f, t2) == 0);
    k.mem.wr16(f, 1600);
    k.mem.wr16(f + 4, 1);
    CHECK(k.RtlTimeFieldsToTime(f, t2) == 0);
}

TEST(RtlMapGenericMask_maps_generic_bits) {
    Env e;
    Kernel& k = e.k;
    const uint32_t mask = e.buf(4), map = e.buf(16);
    k.mem.wr32(map, 0x1);
    k.mem.wr32(map + 4, 0x2);
    k.mem.wr32(map + 8, 0x4);
    k.mem.wr32(map + 12, 0x7);
    k.mem.wr32(mask, fa::GENERIC_READ | fa::GENERIC_WRITE | 0x100);
    k.RtlMapGenericMask(mask, map);
    CHECK(k.mem.rd32(mask) == (0x1u | 0x2u | 0x100u));
}

TEST(printf_family_DbgPrint_RtlSprintf_RtlSnprintf) {
    Env e;
    Kernel& k = e.k;
    const uint32_t args = e.buf(64);
    k.mem.wr32(args, static_cast<uint32_t>(-5));
    k.mem.wr32(args + 4, 0xBEEF);
    k.mem.wr32(args + 8, e.cstr("str"));
    k.mem.wr32(args + 12, 'c');
    k.mem.wr64(args + 16, 0x123456789ull);
    k.mem.wr32(args + 24, e.wstr(u"wide"));
    k.mem.wr32(args + 28, e.ansi("counted"));
    k.mem.wr32(args + 32, 0);
    const uint32_t fmt = e.cstr("%d|%04X|%-5s|%c|%I64x|%S|%Z|%s|%%|%p");
    k.mem.wr32(args + 36, 0x1000);
    CHECK(k.format(fmt, args) == "-5|BEEF|str  |c|123456789|wide|counted|(null)|%|00001000");
    const uint32_t out = e.buf(64);
    CHECK(k.RtlSprintfFrom(out, e.cstr("n=%u"), args + 4) == 7);
    CHECK(k.mem.read_cstr(out) == "n=48879");
    CHECK(k.RtlSnprintfFrom(out, 4, e.cstr("abcdef"), args) == -1);  // truncated, unterminated
    CHECK(k.RtlSnprintfFrom(out, 16, e.cstr("ab%s"), args + 8) == 5);
    CHECK(k.mem.read_cstr(out) == "abstr");
    CHECK(k.RtlSnprintfFrom(out, 3, e.cstr("abc"), args) == 3);
    CHECK(k.DbgPrintFrom(e.cstr("boot %d\n"), args + 12) == st::SUCCESS);
    CHECK(e.saw("DbgPrint: boot 99"));
    CHECK(k.RtlSprintfFrom(k.mem.window() - 2, e.cstr("toolong"), args) == -1);
}

TEST(RtlAssert_and_RtlRip) {
    Env e;
    Kernel& k = e.k;
    k.RtlAssert(e.cstr("x != 0"), e.cstr("game.cpp"), 42, e.cstr("boom"));
    CHECK(e.saw("RtlAssert: 'x != 0' failed at game.cpp:42 boom"));
    CHECK(e.fatals.empty());
    k.RtlRip(e.cstr("XapiThing"), e.cstr("p != NULL"), 0);
    CHECK(e.fatals.size() == 1 && e.fatals[0].find("XapiThing") != std::string::npos);
}
