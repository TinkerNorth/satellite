// SPDX-License-Identifier: LGPL-3.0-or-later
// SATELLITE_BEFORE_STATIC_OBJECTS(step) has `step` called before any static object of the program
// is made, in whatever order the linker was given them. What `step` makes outlives them all.
#pragma once

#if defined(_MSC_VER)
// The C runtime calls what is in .CRT$XCB before .CRT$XCU, where the compiler puts static objects.
// Without /include an optimising linker drops the entry, and with it the call, without a word.
#pragma section(".CRT$XCB", read)
#define SATELLITE_BEFORE_STATIC_OBJECTS(step)                                                      \
    extern "C" __declspec(allocate(".CRT$XCB")) void(__cdecl* const step##Entry)() = &(step);      \
    __pragma(comment(linker, "/include:" #step "Entry"))
#elif defined(__APPLE__)
// Its linker knows no order between objects but the link line's: CMakeLists.txt names these first.
#define SATELLITE_BEFORE_STATIC_OBJECTS(step)                                                      \
    __attribute__((constructor)) static void step##Entry() { (step)(); }
#else
// The lowest number a program may use. Static objects have the highest.
#define SATELLITE_BEFORE_STATIC_OBJECTS(step)                                                      \
    __attribute__((constructor(101))) static void step##Entry() { (step)(); }
#endif
