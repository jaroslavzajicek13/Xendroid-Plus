/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <cwctype>

#include "xenia/kernel/xboxkrnl/xboxkrnl_rtl.h"

#include "xenia/base/arm64_simd.h"
#include "xenia/base/atomic.h"
#include "xenia/base/cvar.h"
#include "xenia/base/pe_image.h"
#include "xenia/cpu/backend/a64/a64_hle_sync_layout.h"
#include "xenia/kernel/guest_scheduler.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xboxkrnl/critical_section_spin.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_private.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"
#include "xenia/kernel/xthread.h"

DEFINE_uint32(
    critical_section_max_spin, 64,
    "Maximum spin iterations in RtlEnterCriticalSection before blocking (0 "
    "disables the cap and uses the guest's spin count up to 65280).",
    "Kernel");

namespace xe {
namespace kernel {
namespace xboxkrnl {
struct X_STRING {
  unsigned short length;
  unsigned short pad;
  uint32_t ptr;
};
// https://msdn.microsoft.com/en-us/library/ff561778
dword_result_t RtlCompareMemory_entry(lpvoid_t source1, lpvoid_t source2,
                                      dword_t length) {
  uint8_t* p1 = source1;
  uint8_t* p2 = source2;

  // Note that the return value is the number of bytes that match, so it's best
  // we just do this ourselves vs. using memcmp.
  // On Windows we could use the builtin function.

  uint32_t c = 0;
  for (uint32_t n = 0; n < length; n++, p1++, p2++) {
    if (*p1 == *p2) {
      c++;
    }
  }

  return c;
}
DECLARE_XBOXKRNL_EXPORT1(RtlCompareMemory, kMemory, kImplemented);

// https://msdn.microsoft.com/en-us/library/ff552123
dword_result_t RtlCompareMemoryUlong_entry(lpvoid_t source, dword_t length,
                                           dword_t pattern) {
  uint32_t num_compared_bytes = 0;

  uint32_t swapped_pattern = xe::byte_swap(pattern.value());

  char* host_source = (char*)source.host_address();

  for (uint32_t aligned_length = length & 0xFFFFFFFCU; aligned_length;
       num_compared_bytes += 4) {
    if (*(uint32_t*)(host_source + num_compared_bytes) != swapped_pattern) {
      break;
    }
    aligned_length = aligned_length - 4;
  }
  return num_compared_bytes;
}
DECLARE_XBOXKRNL_EXPORT1(RtlCompareMemoryUlong, kMemory, kImplemented);

// https://msdn.microsoft.com/en-us/library/ff552263
void RtlFillMemoryUlong_entry(lpvoid_t destination, dword_t length,
                              dword_t pattern) {
  // NOTE: length must be % 4, so we can work on uint32s.
  uint32_t count = length >> 2;

  uint32_t* p = destination.as<uint32_t*>();
  uint32_t swapped_pattern = xe::byte_swap(pattern.value());
  for (uint32_t n = 0; n < count; n++, p++) {
    *p = swapped_pattern;
  }
}
DECLARE_XBOXKRNL_EXPORT1(RtlFillMemoryUlong, kMemory, kImplemented);

static constexpr const unsigned char rtl_lower_table[256] = {
    0x0,  0x1,  0x2,  0x3,  0x4,  0x5,  0x6,  0x7,  0x8,  0x9,  0xA,  0xB,
    0xC,  0xD,  0xE,  0xF,  0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23,
    0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F,
    0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B,
    0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67,
    0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x6E, 0x6F, 0x70, 0x71, 0x72, 0x73,
    0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x5B, 0x5C, 0x5D, 0x5E, 0x5F,
    0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x6B,
    0x6C, 0x6D, 0x6E, 0x6F, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77,
    0x78, 0x79, 0x7A, 0x7B, 0x7C, 0x7D, 0x7E, 0x7F, 0x80, 0x81, 0x82, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D, 0x8E, 0x8F,
    0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0x9B,
    0x9C, 0x9D, 0x9E, 0x9F, 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
    0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF, 0xB0, 0xB1, 0xB2, 0xB3,
    0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF,
    0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xEB,
    0xEC, 0xED, 0xEE, 0xEF, 0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xD7,
    0xF8, 0xF9, 0xFA, 0xFB, 0xFC, 0xFD, 0xFE, 0xDF, 0xE0, 0xE1, 0xE2, 0xE3,
    0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xEB, 0xEC, 0xED, 0xEE, 0xEF,
    0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA, 0xFB,
    0xFC, 0xFD, 0xFE, 0xFF};

static constexpr const unsigned char rtl_upper_table[256] = {
    0x0,  0x1,  0x2,  0x3,  0x4,  0x5,  0x6,  0x7,  0x8,  0x9,  0xA,  0xB,
    0xC,  0xD,  0xE,  0xF,  0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
    0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23,
    0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F,
    0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B,
    0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
    0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x51, 0x52, 0x53,
    0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x5B, 0x5C, 0x5D, 0x5E, 0x5F,
    0x60, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x4B,
    0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57,
    0x58, 0x59, 0x5A, 0x7B, 0x7C, 0x7D, 0x7E, 0x7F, 0x80, 0x81, 0x82, 0x83,
    0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D, 0x8E, 0x8F,
    0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0x9B,
    0x9C, 0x9D, 0x9E, 0x9F, 0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
    0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF, 0xB0, 0xB1, 0xB2, 0xB3,
    0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xBB, 0xBC, 0xBD, 0xBE, 0xBF,
    0xC0, 0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xCB,
    0xCC, 0xCD, 0xCE, 0xCF, 0xD0, 0xD1, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7,
    0xD8, 0xD9, 0xDA, 0xDB, 0xDC, 0xDD, 0xDE, 0xDF, 0xC0, 0xC1, 0xC2, 0xC3,
    0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xCB, 0xCC, 0xCD, 0xCE, 0xCF,
    0xD0, 0xD1, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xF7, 0xD8, 0xD9, 0xDA, 0xDB,
    0xDC, 0xDD, 0xDE, 0x3F};

dword_result_t RtlUpperChar_entry(dword_t in) {
  return rtl_upper_table[in & 0xff];
}
DECLARE_XBOXKRNL_EXPORT1(RtlUpperChar, kNone, kImplemented);

dword_result_t RtlLowerChar_entry(dword_t in) {
  return rtl_lower_table[in & 0xff];
}
DECLARE_XBOXKRNL_EXPORT1(RtlLowerChar, kNone, kImplemented);

static int RtlCompareStringN_impl(uint8_t* string_1, unsigned int string_1_len,
                                  uint8_t* string_2, unsigned int string_2_len,
                                  int case_insensitive) {
  if (string_1_len == 0xFFFFFFFF) {
    uint8_t* string1_strlen_iter = string_1;
    while (*string1_strlen_iter++);
    string_1_len =
        static_cast<unsigned int>(string1_strlen_iter - string_1 - 1);
  }
  if (string_2_len == 0xFFFFFFFF) {
    uint8_t* string2_strlen_iter = string_2;
    while (*string2_strlen_iter++);
    string_2_len =
        static_cast<unsigned int>(string2_strlen_iter - string_2 - 1);
  }
  uint8_t* string1_end = &string_1[std::min(string_2_len, string_1_len)];
  if (case_insensitive) {
    while (string_1 < string1_end) {
      unsigned c1 = *string_1++;
      unsigned c2 = *string_2++;
      if (c1 != c2) {
        unsigned cu1 = rtl_upper_table[c1];
        unsigned cu2 = rtl_upper_table[c2];
        if (cu1 != cu2) {
          return cu1 - cu2;
        }
      }
    }
  } else {
    while (string_1 < string1_end) {
      unsigned c1 = *string_1++;
      unsigned c2 = *string_2++;
      if (c1 != c2) {
        return c1 - c2;
      }
    }
  }
  // why? not sure, but its the original logic
  return string_1_len - string_2_len;
}
dword_result_t RtlCompareStringN_entry(lpstring_t string_1,
                                       dword_t string_1_len,
                                       lpstring_t string_2,
                                       dword_t string_2_len,
                                       dword_t case_insensitive) {
  return RtlCompareStringN_impl(
      reinterpret_cast<uint8_t*>(string_1.host_address()), string_1_len,
      reinterpret_cast<uint8_t*>(string_2.host_address()), string_2_len,
      case_insensitive);
}

DECLARE_XBOXKRNL_EXPORT1(RtlCompareStringN, kNone, kImplemented);

dword_result_t RtlCompareString_entry(lpvoid_t string_1, lpvoid_t string_2,
                                      dword_t case_insensitive) {
  X_STRING* xs1 = string_1.as<X_STRING*>();
  X_STRING* xs2 = string_2.as<X_STRING*>();

  unsigned length_1 = xe::load_and_swap<uint16_t>(&xs1->length);
  unsigned length_2 = xe::load_and_swap<uint16_t>(&xs2->length);

  uint32_t ptr_1 = xe::load_and_swap<uint32_t>(&xs1->ptr);

  uint32_t ptr_2 = xe::load_and_swap<uint32_t>(&xs2->ptr);

  auto kmem = kernel_memory();

  return RtlCompareStringN_impl(
      kmem->TranslateVirtual<uint8_t*>(ptr_1), length_1,
      kmem->TranslateVirtual<uint8_t*>(ptr_2), length_2, case_insensitive);
}
DECLARE_XBOXKRNL_EXPORT1(RtlCompareString, kNone, kImplemented);
// https://msdn.microsoft.com/en-us/library/ff561918
void RtlInitAnsiString_entry(pointer_t<X_ANSI_STRING> destination,
                             lpstring_t source) {
  if (source) {
    uint16_t length = (uint16_t)strlen(source);
    destination->length = length;
    destination->maximum_length = length + 1;
  } else {
    destination->reset();
  }

  destination->pointer = source.guest_address();
}
DECLARE_XBOXKRNL_EXPORT1(RtlInitAnsiString, kNone, kImplemented);
// https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-rtlupcaseunicodechar
dword_result_t RtlUpcaseUnicodeChar_entry(dword_t SourceCharacter) {
  return static_cast<uint32_t>(std::towupper(
      static_cast<wint_t>(static_cast<uint32_t>(SourceCharacter))));
}
DECLARE_XBOXKRNL_EXPORT1(RtlUpcaseUnicodeChar, kNone, kImplemented);

// https://msdn.microsoft.com/en-us/library/ff561899
void RtlFreeAnsiString_entry(pointer_t<X_ANSI_STRING> string) {
  if (string->pointer) {
    kernel_memory()->SystemHeapFree(string->pointer);
  }

  string->reset();
}
DECLARE_XBOXKRNL_EXPORT1(RtlFreeAnsiString, kNone, kImplemented);

// https://msdn.microsoft.com/en-us/library/ff561934
pointer_result_t RtlInitUnicodeString_entry(
    pointer_t<X_UNICODE_STRING> destination, lpu16string_t source) {
  if (source) {
    destination->length = (uint16_t)source.value().size() * 2;
    destination->maximum_length = (uint16_t)(source.value().size() + 1) * 2;
    destination->pointer = source.guest_address();
  } else {
    destination->reset();
  }
  return destination.guest_address();
}
DECLARE_XBOXKRNL_EXPORT1(RtlInitUnicodeString, kNone, kImplemented);

// https://msdn.microsoft.com/en-us/library/ff561903
void RtlFreeUnicodeString_entry(pointer_t<X_UNICODE_STRING> string) {
  if (string->pointer) {
    kernel_memory()->SystemHeapFree(string->pointer);
  }

  string->reset();
}
DECLARE_XBOXKRNL_EXPORT1(RtlFreeUnicodeString, kNone, kImplemented);

void RtlCopyString_entry(pointer_t<X_ANSI_STRING> destination,
                         pointer_t<X_ANSI_STRING> source) {
  if (!source) {
    destination->length = 0;
    return;
  }

  auto length = std::min(destination->maximum_length, source->length);
  if (length > 0) {
    auto dst_buf = kernel_memory()->TranslateVirtual(destination->pointer);
    auto src_buf = kernel_memory()->TranslateVirtual(source->pointer);
    std::memcpy(dst_buf, src_buf, length);
  }
  destination->length = length;
}
DECLARE_XBOXKRNL_EXPORT1(RtlCopyString, kNone, kImplemented);

void RtlCopyUnicodeString_entry(pointer_t<X_UNICODE_STRING> destination,
                                pointer_t<X_UNICODE_STRING> source) {
  if (!source) {
    destination->length = 0;
    return;
  }

  auto length = std::min(destination->maximum_length, source->length);
  if (length > 0) {
    auto dst_buf = kernel_memory()->TranslateVirtual(destination->pointer);
    auto src_buf = kernel_memory()->TranslateVirtual(source->pointer);
    // Lengths are in bytes, not characters.
    std::memcpy(dst_buf, src_buf, length);
  }
  destination->length = length;
  // Like NT, terminate the copy when the destination has room for it.
  if (destination->pointer && length + 2 <= destination->maximum_length) {
    auto dst_buf =
        kernel_memory()->TranslateVirtual<uint16_t*>(destination->pointer);
    dst_buf[length / 2] = 0;
  }
}
DECLARE_XBOXKRNL_EXPORT1(RtlCopyUnicodeString, kNone, kImplemented);

// https://msdn.microsoft.com/en-us/library/ff562969
dword_result_t RtlUnicodeStringToAnsiString_entry(
    pointer_t<X_ANSI_STRING> destination_ptr,
    pointer_t<X_UNICODE_STRING> source_ptr, dword_t alloc_dest) {
  // NTSTATUS
  // _Inout_  PANSI_STRING DestinationString,
  // _In_     PCUNICODE_STRING SourceString,
  // _In_     BOOLEAN AllocateDestinationString

  std::u16string unicode_str =
      util::TranslateUnicodeString(kernel_memory(), source_ptr);
  std::string ansi_str = xe::to_utf8(unicode_str);
  if (ansi_str.size() > 0xFFFF - 1) {
    return X_STATUS_INVALID_PARAMETER_2;
  }

  X_STATUS result = X_STATUS_SUCCESS;
  if (alloc_dest) {
    uint32_t buffer_ptr =
        kernel_memory()->SystemHeapAlloc(uint32_t(ansi_str.size() + 1));

    memcpy(kernel_memory()->TranslateVirtual(buffer_ptr), ansi_str.data(),
           ansi_str.size() + 1);
    destination_ptr->length = static_cast<uint16_t>(ansi_str.size());
    destination_ptr->maximum_length =
        static_cast<uint16_t>(ansi_str.size() + 1);
    destination_ptr->pointer = static_cast<uint32_t>(buffer_ptr);
  } else {
    uint32_t buffer_capacity = destination_ptr->maximum_length;
    if (!buffer_capacity) {
      return X_STATUS_BUFFER_OVERFLOW;
    }
    auto buffer_ptr =
        kernel_memory()->TranslateVirtual(destination_ptr->pointer);
    size_t copy_length = ansi_str.size();
    if (buffer_capacity < ansi_str.size() + 1) {
      // Too large - we just write what we can.
      result = X_STATUS_BUFFER_OVERFLOW;
      copy_length = buffer_capacity - 1;
    }
    std::copy_n(ansi_str.data(), copy_length, buffer_ptr);
    buffer_ptr[copy_length] = 0;  // \0
    destination_ptr->length = static_cast<uint16_t>(copy_length);
  }
  return result;
}
DECLARE_XBOXKRNL_EXPORT1(RtlUnicodeStringToAnsiString, kNone, kImplemented);

// https://msdn.microsoft.com/en-us/library/ff553113
dword_result_t RtlMultiByteToUnicodeN_entry(lpword_t destination_ptr,
                                            dword_t destination_len,
                                            lpdword_t written_ptr,
                                            pointer_t<uint8_t> source_ptr,
                                            dword_t source_len) {
  uint32_t copy_len = destination_len >> 1;
  copy_len = copy_len < source_len ? copy_len : source_len.value();

  // TODO(benvanik): maybe use MultiByteToUnicode on Win32? would require
  // swapping.

  for (uint32_t i = 0; i < copy_len; i++) {
    destination_ptr[i] = source_ptr[i];
  }

  if (written_ptr.guest_address() != 0) {
    *written_ptr = copy_len << 1;
  }

  return 0;
}
DECLARE_XBOXKRNL_EXPORT3(RtlMultiByteToUnicodeN, kNone, kImplemented,
                         kHighFrequency, kSketchy);

// https://msdn.microsoft.com/en-us/library/ff553261
dword_result_t RtlUnicodeToMultiByteN_entry(pointer_t<uint8_t> destination_ptr,
                                            dword_t destination_len,
                                            lpdword_t written_ptr,
                                            lpword_t source_ptr,
                                            dword_t source_len) {
  uint32_t copy_len = source_len >> 1;
  copy_len = copy_len < destination_len ? copy_len : destination_len.value();

  // TODO(benvanik): maybe use UnicodeToMultiByte on Win32?
  for (uint32_t i = 0; i < copy_len; i++) {
    uint16_t c = source_ptr[i];
    destination_ptr[i] = c < 256 ? (uint8_t)c : '?';
  }

  if (written_ptr.guest_address() != 0) {
    *written_ptr = copy_len;
  }
  return 0;
}
DECLARE_XBOXKRNL_EXPORT3(RtlUnicodeToMultiByteN, kNone, kImplemented,
                         kHighFrequency, kSketchy);

dword_result_t RtlDowncaseUnicodeChar_entry(word_t unicode_char) {
  return std::towlower(unicode_char);
}
DECLARE_XBOXKRNL_EXPORT1(RtlDowncaseUnicodeChar, kNone, kImplemented);

// https://undocumented.ntinternals.net/UserMode/Undocumented%20Functions/Executable%20Images/RtlImageNtHeader.html
static XIMAGE_NT_HEADERS32* ImageNtHeader(uint8_t* module) {
  if (!module) {
    return 0;
  }

  // Little-endian! no swapping!

  auto dos_header = module;
  auto dos_magic = *reinterpret_cast<const uint16_t*>(&dos_header[0x00]);
  if (dos_magic != 0x5A4D) {  // 'MZ'
    return 0;
  }
  auto dos_lfanew = *reinterpret_cast<const int32_t*>(&dos_header[0x3C]);

  auto nt_header = &dos_header[dos_lfanew];
  auto nt_magic = *reinterpret_cast<const uint32_t*>(&nt_header[0x00]);
  if (nt_magic != 0x4550) {  // 'PE'
    return 0;
  }
  return reinterpret_cast<XIMAGE_NT_HEADERS32*>(nt_header);
}

pointer_result_t RtlImageNtHeader_entry(lpvoid_t module) {
  auto result = ImageNtHeader(module.as<uint8_t*>());
  if (!result) {
    return 0;
  }

  return kernel_memory()->HostToGuestVirtual(result);
}
DECLARE_XBOXKRNL_EXPORT1(RtlImageNtHeader, kNone, kImplemented);
// https://learn.microsoft.com/en-us/windows/win32/api/dbghelp/nf-dbghelp-imagedirectoryentrytodata
dword_result_t RtlImageDirectoryEntryToData_entry(dword_t Base,
                                                  dword_t MappedAsImage_,
                                                  word_t DirectoryEntry,
                                                  dword_t Size,
                                                  const ppc_context_t& ctx) {
  bool MappedAsImage = static_cast<unsigned char>(MappedAsImage_);
  uint32_t aligned_base = Base;
  if ((Base & 1) != 0) {
    aligned_base = Base & 0xFFFFFFFE;
    MappedAsImage = false;
  }
  XIMAGE_NT_HEADERS32* nt_header =
      ImageNtHeader(ctx->TranslateVirtual<uint8_t*>(aligned_base));

  if (!nt_header) {
    return 0;
  }
  if (nt_header->OptionalHeader.Magic != XIMAGE_NT_OPTIONAL_HDR32_MAGIC) {
    return 0;
  }
  if (DirectoryEntry >= nt_header->OptionalHeader.NumberOfRvaAndSizes) {
    return 0;
  }
  uint32_t Address =
      nt_header->OptionalHeader.DataDirectory[DirectoryEntry].VirtualAddress;
  if (!Address) {
    return 0;
  }
  xe::store_and_swap<uint32_t>(
      ctx->TranslateVirtual(Size),
      nt_header->OptionalHeader.DataDirectory[DirectoryEntry].Size);
  if (MappedAsImage || Address < nt_header->OptionalHeader.SizeOfHeaders) {
    return aligned_base + Address;
  }

  uint32_t n_sections = nt_header->FileHeader.NumberOfSections;
  XIMAGE_SECTION_HEADER* v8 = reinterpret_cast<XIMAGE_SECTION_HEADER*>(
      reinterpret_cast<char*>(&nt_header->OptionalHeader) +
      nt_header->FileHeader.SizeOfOptionalHeader);
  if (!n_sections) {
    return 0;
  }

  uint32_t i = 0;
  while (true) {
    uint32_t section_virtual_address = v8->VirtualAddress;
    uint32_t sizeof_section = v8->SizeOfRawData;
    if (Address >= section_virtual_address &&
        Address < sizeof_section + section_virtual_address) {
      break;
    }
    ++i;
    ++v8;
    if (i >= n_sections) {
      return 0;
    }
  }

  if (v8) {
    return aligned_base + Address - v8->VirtualAddress;
  }
  return 0;
}

DECLARE_XBOXKRNL_EXPORT1(RtlImageDirectoryEntryToData, kNone, kImplemented);

pointer_result_t RtlImageXexHeaderField_entry(pointer_t<xex2_header> xex_header,
                                              dword_t field_dword) {
  uint32_t field_value = 0;
  uint32_t field = field_dword;  // VS acts weird going from dword_t -> enum

  if (!xex_header) {
    return field_value;
  }

  UserModule::GetOptHeader(kernel_memory(), xex_header, xex2_header_keys(field),
                           &field_value);

  return field_value;
}
DECLARE_XBOXKRNL_EXPORT1(RtlImageXexHeaderField, kNone, kImplemented);

// Unfortunately the Windows RTL_CRITICAL_SECTION object is bigger than the one
// on the 360 (32b vs. 28b). This means that we can't do in-place splatting of
// the critical sections. Also, the 360 never calls RtlDeleteCriticalSection
// so we can't clean up the native handles.
//
// Because of this, we reimplement it poorly. Hooray.
// We have 28b to work with so we need to be careful. We map our struct directly
// into guest memory, as it should be opaque and so long as our size is right
// the user code will never know.
//
// Ref:
// https://web.archive.org/web/20161214022602/https://msdn.microsoft.com/en-us/magazine/cc164040.aspx
// Ref:
// https://github.com/reactos/reactos/blob/master/sdk/lib/rtl/critical.c

// This structure tries to match the one on the 360 as best I can figure out.
// Unfortunately some games have the critical sections pre-initialized in
// their embedded data and InitializeCriticalSection will never be called.
#pragma pack(push, 1)
struct X_RTL_CRITICAL_SECTION {
  X_DISPATCH_HEADER header;
  int32_t lock_count;               // 0x10 -1 -> 0 on first lock
  xe::be<int32_t> recursion_count;  // 0x14  0 -> 1 on first lock
  xe::be<uint32_t> owning_thread;   // 0x18 PKTHREAD 0 unless locked
};
#pragma pack(pop)
static_assert_size(X_RTL_CRITICAL_SECTION, 28);
static_assert(offsetof(X_RTL_CRITICAL_SECTION, lock_count) ==
              cpu::backend::a64::kRtlCsLockCountOffset);
static_assert(offsetof(X_RTL_CRITICAL_SECTION, recursion_count) ==
              cpu::backend::a64::kRtlCsRecursionCountOffset);
static_assert(offsetof(X_RTL_CRITICAL_SECTION, owning_thread) ==
              cpu::backend::a64::kRtlCsOwningThreadOffset);

void xeRtlInitializeCriticalSection(X_RTL_CRITICAL_SECTION* cs,
                                    uint32_t cs_ptr) {
  cs->header.type = X_DISPATCHER_FLAGS::DISPATCHER_AUTO_RESET_EVENT;
  cs->header.absolute = 0;  // spin count div 256
  cs->header.signal_state = 0;
  cs->lock_count = -1;
  cs->recursion_count = 0;
  cs->owning_thread = 0;
}

void RtlInitializeCriticalSection_entry(pointer_t<X_RTL_CRITICAL_SECTION> cs) {
  xeRtlInitializeCriticalSection(cs, cs.guest_address());
}
DECLARE_XBOXKRNL_EXPORT1(RtlInitializeCriticalSection, kNone, kImplemented);

X_STATUS xeRtlInitializeCriticalSectionAndSpinCount(X_RTL_CRITICAL_SECTION* cs,
                                                    uint32_t cs_ptr,
                                                    uint32_t spin_count) {
  // Spin count is rounded up to 256 intervals then packed in.
  // uint32_t spin_count_div_256 = (uint32_t)floor(spin_count / 256.0f + 0.5f);
  uint32_t spin_count_div_256 = (spin_count + 255) >> 8;
  if (spin_count_div_256 > 255) {
    spin_count_div_256 = 255;
  }

  cs->header.type = X_DISPATCHER_FLAGS::DISPATCHER_AUTO_RESET_EVENT;
  cs->header.absolute = spin_count_div_256;
  cs->header.signal_state = 0;
  cs->lock_count = -1;
  cs->recursion_count = 0;
  cs->owning_thread = 0;

  return X_STATUS_SUCCESS;
}

dword_result_t RtlInitializeCriticalSectionAndSpinCount_entry(
    pointer_t<X_RTL_CRITICAL_SECTION> cs, dword_t spin_count) {
  return xeRtlInitializeCriticalSectionAndSpinCount(cs, cs.guest_address(),
                                                    spin_count);
}
DECLARE_XBOXKRNL_EXPORT2(RtlInitializeCriticalSectionAndSpinCount, kNone,
                         kImplemented, kHighFrequency);

static void CriticalSectionPrefetchW(const void* vp) {
#if XE_ARCH_AMD64 == 1
  if (amd64::GetFeatureFlags() & amd64::kX64EmitPrefetchW) {
    swcache::PrefetchW(vp);
  }
#endif
}

void RtlEnterCriticalSection_entry(pointer_t<X_RTL_CRITICAL_SECTION> cs) {
  if (!cs.guest_address()) {
    XELOGE("Null critical section in RtlEnterCriticalSection!");
    return;
  }
  CriticalSectionPrefetchW(&cs->lock_count);
  XThread* current_thread = XThread::GetCurrentThread();
  uint32_t cur_thread = current_thread->guest_object();
  uint32_t spin_count = ComputeCriticalSectionSpinLimit(
      uint32_t(cs->header.absolute) * 256u, cvars::critical_section_max_spin);

  const uint32_t owner_thread = cs->owning_thread;
  if (owner_thread == cur_thread) {
    // We already own the lock.
    xe::atomic_inc(&cs->lock_count);
    cs->recursion_count++;
    return;
  }

  // Avoid burning spin iterations when the owning fiber is scheduled/parked on
  // the same GuestScheduler dispatch CPU and cannot run until we yield/block.
  if (spin_count > 0 && owner_thread != 0 && GuestScheduler::enabled()) {
    if (XThread* self = XThread::GetCurrentFiberThread()) {
      if ((owner_thread & 0x3u) == 0 &&
          self->memory()->LookupHeap(owner_thread) != nullptr) {
        auto* owner_kthread =
            self->memory()->TranslateVirtual<X_KTHREAD*>(owner_thread);
        auto* self_kthread = self->guest_object<X_KTHREAD>();
        auto* scheduler = self->kernel_state()->guest_scheduler();
        if (ShouldZeroCriticalSectionSpinForCoresidentOwner(
                true, true, scheduler->DispatchCpuOf(owner_kthread->current_cpu),
                scheduler->DispatchCpuOf(self_kthread->current_cpu))) {
          spin_count = 0;
        }
      }
    }
  }

  // Spin loop
  while (spin_count--) {
    if (xe::atomic_load_relaxed(&cs->lock_count) == -1 &&
        xe::atomic_cas(-1, 0, &cs->lock_count)) {
      // Acquired.
      cs->owning_thread = cur_thread;
      cs->recursion_count = 1;
      return;
    }
    PauseCriticalSectionSpin();
  }

  if (xe::atomic_inc(&cs->lock_count) != 0) {
    // Create a full waiter.
    XThread* self = XThread::GetCurrentFiberThread();
    XThread::ScopedCheckpointYield yield_scope(
        self, XThread::CheckpointYieldKind::kRtlEnterCriticalSection,
        XThread::CheckpointWaitReturnKind::kVoid);
    if (self) {
      self->checkpoint_yield().aux_ptr_1 = cs.guest_address();
    }
    xeKeWaitForSingleObject(reinterpret_cast<void*>(cs.host_address()), 8, 0, 0,
                            nullptr);
  }

  assert_true(cs->owning_thread == 0);
  cs->owning_thread = cur_thread;
  cs->recursion_count = 1;
}
DECLARE_XBOXKRNL_EXPORT2(RtlEnterCriticalSection, kNone, kImplemented,
                         kHighFrequency);

void xeRtlCompleteCriticalSectionWait(uint32_t cs_guest_ptr,
                                      uint32_t object_handle,
                                      cpu::ppc::PPCContext* ctx) {
  auto* cs = ctx->TranslateVirtual<X_RTL_CRITICAL_SECTION*>(cs_guest_ptr);
  object_ref<XObject> obj;
  if (object_handle) {
    obj = ctx->kernel_state->object_table()->LookupObject<XObject>(
        object_handle);
  }
  if (!obj) {
    obj = XObject::GetNativeObject<XObject>(ctx->kernel_state, cs);
  }
  if (obj) {
    obj->Wait(8, 0, 0, nullptr);
  }
  uint32_t cur_thread = XThread::GetCurrentThread()->guest_object();
  assert_true(cs->owning_thread == 0);
  cs->owning_thread = cur_thread;
  cs->recursion_count = 1;
}

dword_result_t RtlTryEnterCriticalSection_entry(
    pointer_t<X_RTL_CRITICAL_SECTION> cs) {
  if (!cs.guest_address()) {
    XELOGE("Null critical section in RtlTryEnterCriticalSection!");
    return 1;  // pretend we got the critical section.
  }
  CriticalSectionPrefetchW(&cs->lock_count);
  uint32_t thread = XThread::GetCurrentThread()->guest_object();

  if (xe::atomic_cas(-1, 0, &cs->lock_count)) {
    // Able to steal the lock right away.
    cs->owning_thread = thread;
    cs->recursion_count = 1;
    return 1;
  } else if (cs->owning_thread == thread) {
    // Already own the lock.
    xe::atomic_inc(&cs->lock_count);
    ++cs->recursion_count;
    return 1;
  }

  // Failed to acquire lock.
  return 0;
}
DECLARE_XBOXKRNL_EXPORT2(RtlTryEnterCriticalSection, kNone, kImplemented,
                         kHighFrequency);

void RtlLeaveCriticalSection_entry(pointer_t<X_RTL_CRITICAL_SECTION> cs) {
  if (!cs.guest_address()) {
    XELOGE("Null critical section in RtlLeaveCriticalSection!");
    return;
  }
  // Retail RtlLeaveCriticalSection does not check ownership, it just
  // decrements. A non-owner leave is a caller error but titles rely on it, so
  // log not assert.
  uint32_t leaving_thread = XThread::GetCurrentThread()->guest_object();
  if (cs->owning_thread != leaving_thread) {
    XELOGD(
        "RtlLeaveCriticalSection {:08X} left by non-owner (owner {:08X}, "
        "caller "
        "{:08X})",
        cs.guest_address(), uint32_t(cs->owning_thread), leaving_thread);
  }

  // Drop recursion count - if it isn't zero we still have the lock.
  assert_true(cs->recursion_count > 0);
  if (--cs->recursion_count != 0) {
    assert_true(cs->recursion_count >= 0);

    xe::atomic_dec(&cs->lock_count);
    return;
  }

  // Not owned - unlock!
  cs->owning_thread = 0;
  if (xe::atomic_dec(&cs->lock_count) != -1) {
    // There were waiters - wake one of them.
    xeKeSetEvent(reinterpret_cast<X_KEVENT*>(cs.host_address()), 1, 0);
  }
}
DECLARE_XBOXKRNL_EXPORT2(RtlLeaveCriticalSection, kNone, kImplemented,
                         kHighFrequency);

void xeRtlLeaveCriticalSectionWakeTrampoline(cpu::ppc::PPCContext* ctx) {
  const uint32_t cs_guest = static_cast<uint32_t>(ctx->r[3]);
  if (!cs_guest) {
    return;
  }
  auto* cs = ctx->TranslateVirtual<X_RTL_CRITICAL_SECTION*>(cs_guest);
  xeKeSetEvent(reinterpret_cast<X_KEVENT*>(cs), 1, 0);
}

struct X_TIME_FIELDS {
  xe::be<uint16_t> year;
  xe::be<uint16_t> month;
  xe::be<uint16_t> day;
  xe::be<uint16_t> hour;
  xe::be<uint16_t> minute;
  xe::be<uint16_t> second;
  xe::be<uint16_t> milliseconds;
  xe::be<uint16_t> weekday;
};
static_assert_size(X_TIME_FIELDS, 16);

// https://docs.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-rtltimetotimefields
void RtlTimeToTimeFields_entry(lpqword_t time_ptr,
                               pointer_t<X_TIME_FIELDS> time_fields_ptr) {
  // Use host clock because we don't want scaling to be applied, just conversion
  using xe::chrono::WinSystemClock;
  auto tp =
      WinSystemClock::to_sys(WinSystemClock::from_file_time(time_ptr.value()));
  auto dp = date::floor<date::days>(tp);
  auto year_month_day = date::year_month_day{dp};
  auto weekday = date::weekday{dp};
  auto time = date::hh_mm_ss{date::floor<std::chrono::milliseconds>(tp - dp)};
  time_fields_ptr->year = static_cast<int>(year_month_day.year());
  time_fields_ptr->month = static_cast<unsigned>(year_month_day.month());
  time_fields_ptr->day = static_cast<unsigned>(year_month_day.day());
  time_fields_ptr->weekday = weekday.c_encoding();
  time_fields_ptr->hour = time.hours().count();
  time_fields_ptr->minute = time.minutes().count();
  time_fields_ptr->second = static_cast<uint16_t>(time.seconds().count());
  time_fields_ptr->milliseconds =
      static_cast<uint16_t>(time.subseconds().count());
}
DECLARE_XBOXKRNL_EXPORT1(RtlTimeToTimeFields, kNone, kImplemented);

// https://docs.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-rtltimefieldstotime
dword_result_t RtlTimeFieldsToTime_entry(
    pointer_t<X_TIME_FIELDS> time_fields_ptr, lpqword_t time_ptr) {
  using xe::chrono::WinSystemClock;
  if (time_fields_ptr->year < 1601 || time_fields_ptr->month < 1 ||
      time_fields_ptr->month > 12 || time_fields_ptr->day < 1 ||
      time_fields_ptr->day > 31 || time_fields_ptr->hour > 23 ||
      time_fields_ptr->minute > 59 || time_fields_ptr->second > 59 ||
      time_fields_ptr->milliseconds > 999) {
    return 0;
  }
  auto year = date::year{time_fields_ptr->year};
  auto month = date::month{time_fields_ptr->month};
  auto day = date::day{time_fields_ptr->day};
  auto year_month_day = date::year_month_day{year, month, day};
  if (!year_month_day.ok()) {
    return 0;
  }
  auto dp = static_cast<date::sys_days>(year_month_day);
  std::chrono::system_clock::time_point time = dp;
  time += std::chrono::hours{time_fields_ptr->hour};
  time += std::chrono::minutes{time_fields_ptr->minute};
  time += std::chrono::seconds{time_fields_ptr->second};
  time += std::chrono::milliseconds{time_fields_ptr->milliseconds};
  *time_ptr = WinSystemClock::to_file_time(WinSystemClock::from_sys(time));
  return 1;
}
DECLARE_XBOXKRNL_EXPORT1(RtlTimeFieldsToTime, kNone, kImplemented);

// Standard CRC-32 (IEEE, reflected 0xEDB88320), using runtime-detected ARMv8
// CRC32 instructions when available and table fallback otherwise.
dword_result_t RtlComputeCrc32_entry(dword_t seed, lpvoid_t buffer,
                                     dword_t length) {
  if (!length) {
    return seed.value();
  }
  return xe::arm64::Crc32Ieee(seed, buffer.as<const uint8_t*>(), length);
}
DECLARE_XBOXKRNL_EXPORT1(RtlComputeCrc32, kNone, kImplemented);

static void RtlRip_entry(const ppc_context_t& ctx) {
  uint32_t arg1 = static_cast<uint32_t>(ctx->r[3]);
  uint32_t arg2 = static_cast<uint32_t>(ctx->r[4]);
  const char* msg_str1 = "";

  const char* msg_str2 = "";

  if (arg1) {
    msg_str1 = ctx->TranslateVirtual<const char*>(arg1);
  }

  if (arg2) {
    msg_str2 = ctx->TranslateVirtual<const char*>(arg2);
  }

  XELOGE("RtlRip called, arg1 = {}, arg2 = {}\n", msg_str1, msg_str2);

  // we should break here... not sure what to do exactly
}
DECLARE_XBOXKRNL_EXPORT1(RtlRip, kNone, kImportant);

void xeRtlGetStackLimits(PPCContext* context, uint32_t* out_end,
                         uint32_t* out_base) {
  auto kpcr = context->TranslateVirtualGPR<X_KPCR*>(context->r[13]);
  if (kpcr->use_alternative_stack) {
    *out_base = kpcr->alt_stack_base_ptr;
    *out_end = kpcr->alt_stack_end_ptr;
  } else {
    *out_base = kpcr->stack_base_ptr;
    *out_end = kpcr->stack_end_ptr;
  }
}

void RtlGetStackLimits_entry(lpdword_t out_end, lpdword_t out_base,
                             const ppc_context_t& ctx) {
  uint32_t stack_base;
  uint32_t stack_end;
  xeRtlGetStackLimits(ctx, &stack_end, &stack_base);
  *out_base = stack_base;
  *out_end = stack_end;
}
DECLARE_XBOXKRNL_EXPORT1(RtlGetStackLimits, kNone, kImplemented);

// The kernel's RtlCaptureContext is a system call and reports the iar after its
// sc, where an unwinder finds no function entry and steps out to lr. The
// caller's import thunk has no function entry either, so it stands in.
static uint32_t CapturedContextIar(uint32_t lr) {
  if (auto module = kernel_state()->GetUserModuleForAddress(lr)) {
    for (const auto& library : *module->xex_module()->import_libraries()) {
      if (library.name != "xboxkrnl") {
        continue;
      }
      for (const auto& import : library.imports) {
        if (import.ordinal == ordinals::RtlCaptureContext &&
            import.thunk_address) {
          return import.thunk_address;
        }
      }
    }
  }
  return lr;
}

void StoreContextRecord(uint8_t* p, const PPCContext* ctx, uint32_t iar,
                        uint32_t lr) {
  xe::store_and_swap<uint32_t>(p + kContextFlags,
                               kContextControl | kContextFloatingPoint |
                                   kContextInteger | kContextVector);
  xe::store_and_swap<uint32_t>(p + kContextMsr,
                               static_cast<uint32_t>(ctx->msr));
  xe::store_and_swap<uint32_t>(p + kContextIar, iar);
  xe::store_and_swap<uint32_t>(p + kContextLr, lr);
  xe::store_and_swap<uint64_t>(p + kContextCtr, ctx->ctr);
  for (size_t i = 0; i < 32; ++i) {
    xe::store_and_swap<uint64_t>(p + kContextGpr + i * 8, ctx->r[i]);
  }
  xe::store_and_swap<uint32_t>(p + kContextCr,
                               static_cast<uint32_t>(ctx->cr()));
  xe::store_and_swap<uint32_t>(p + kContextXer, ctx->xer());
  xe::store_and_swap<uint64_t>(p + kContextFpscr, ctx->fpscr.value);
  for (size_t i = 0; i < 32; ++i) {
    xe::store_and_swap<double>(p + kContextFpr + i * 8, ctx->f[i]);
  }
  xe::store_and_swap<uint32_t>(p + kContextUserModeControl, 0);
  for (size_t i = 0; i < 4; ++i) {
    xe::store_and_swap<uint32_t>(p + kContextVscr + i * 4,
                                 ctx->vscr_vec.u32[i]);
  }
  for (size_t i = 0; i < 128; ++i) {
    for (size_t j = 0; j < 4; ++j) {
      xe::store_and_swap<uint32_t>(p + kContextVr + i * 16 + j * 4,
                                   ctx->v[i].u32[j]);
    }
  }
}

uint32_t LoadContextRecord(const uint8_t* p, PPCContext* ctx) {
  ctx->lr = xe::load_and_swap<uint32_t>(p + kContextLr);
  ctx->ctr = xe::load_and_swap<uint64_t>(p + kContextCtr);
  for (size_t i = 0; i < 32; ++i) {
    ctx->r[i] = xe::load_and_swap<uint64_t>(p + kContextGpr + i * 8);
  }
  ctx->set_cr(xe::load_and_swap<uint32_t>(p + kContextCr));
  ctx->set_xer(xe::load_and_swap<uint32_t>(p + kContextXer));
  ctx->fpscr.value = xe::load_and_swap<uint64_t>(p + kContextFpscr);
  for (size_t i = 0; i < 32; ++i) {
    ctx->f[i] = xe::load_and_swap<double>(p + kContextFpr + i * 8);
  }
  for (size_t i = 0; i < 4; ++i) {
    ctx->vscr_vec.u32[i] =
        xe::load_and_swap<uint32_t>(p + kContextVscr + i * 4);
  }
  for (size_t i = 0; i < 128; ++i) {
    for (size_t j = 0; j < 4; ++j) {
      ctx->v[i].u32[j] =
          xe::load_and_swap<uint32_t>(p + kContextVr + i * 16 + j * 4);
    }
  }
  return xe::load_and_swap<uint32_t>(p + kContextIar);
}

// The import thunk leaves the caller's registers in the guest context.
void RtlCaptureContext_entry(lpvoid_t context_record,
                             const ppc_context_t& ctx) {
  const uint32_t lr = static_cast<uint32_t>(ctx->lr);
  StoreContextRecord(context_record.as<uint8_t*>(), ctx, CapturedContextIar(lr),
                     lr);
}
DECLARE_XBOXKRNL_EXPORT1(RtlCaptureContext, kNone, kImplemented);

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

DECLARE_XBOXKRNL_EMPTY_REGISTER_EXPORTS(Rtl);
