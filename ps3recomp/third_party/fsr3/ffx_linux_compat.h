/*
 * What AMD's FidelityFX sources take from Microsoft's C library, for GCC and Clang on Linux.
 *
 * mnc: new, MIT like the rest of this runtime. Put in front of AMD's files by the build (-include), so that those stay as
 * they are. Only what the upscaler's files use is here: the standard headers that Microsoft's compiler brings along
 * without being asked, _countof, and three functions that copy or print into a buffer of a known size.
 *
 * Microsoft's functions end the program when the text does not fit. These cut it. The texts are names of resources and
 * passes, all of them far shorter than their buffers.
 */

#ifndef PS3RECOMP_FFX_LINUX_COMPAT_H
#define PS3RECOMP_FFX_LINUX_COMPAT_H

#ifndef _WIN32

#ifdef __cplusplus

#include <codecvt>
#include <locale>
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

/* The number of elements of an array. A pointer does not compile. */
template <typename Element, size_t Count>
char (&ps3recomp_array_of_chars(const Element (&)[Count]))[Count];
#define _countof(array) sizeof(ps3recomp_array_of_chars(array))

/* Copies what fits and always ends the text. 0 = all of it fitted. */
template <typename Character>
inline int ps3recomp_copy_text(Character* to, size_t room, const Character* from)
{
    if (!to || !room) return -1;
    size_t length = 0;
    for (; from && from[length] && length + 1 < room; length++) to[length] = from[length];
    to[length] = 0;
    return from && from[length] ? -1 : 0;
}

/* Each in the two forms that AMD's files call: with the room in elements, or with an array that says it by itself. */
inline int strcpy_s(char* to, size_t room, const char* from) { return ps3recomp_copy_text(to, room, from); }
inline int wcscpy_s(wchar_t* to, size_t room, const wchar_t* from) { return ps3recomp_copy_text(to, room, from); }
template <size_t Room>
inline int strcpy_s(char (&to)[Room], const char* from) { return ps3recomp_copy_text(to, Room, from); }
template <size_t Room>
inline int wcscpy_s(wchar_t (&to)[Room], const wchar_t* from) { return ps3recomp_copy_text(to, Room, from); }

/* Prints into a buffer. Returns the length of what is in there, as the callers go on writing behind it. */
__attribute__((format(printf, 3, 4)))
inline int sprintf_s(char* to, size_t room, const char* format, ...)
{
    if (!to || !room) return -1;
    va_list values;
    va_start(values, format);
    const int length = vsnprintf(to, room, format, values);
    va_end(values);
    return length < 0 || (size_t)length < room ? length : (int)(room - 1);
}

#endif /* __cplusplus */

#endif /* !_WIN32 */

#endif /* PS3RECOMP_FFX_LINUX_COMPAT_H */
