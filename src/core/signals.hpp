#pragma once

namespace playfin::core {

// A write to a connection the other side has closed raises SIGPIPE, whose default ends the process with no trace.
// FFmpeg and curl ask the kernel not to with MSG_NOSIGNAL, but the PS4's musl headers carry Linux's value (0x4000)
// where the PS4 kernel (FreeBSD) expects 0x20000: a stream the server had closed (a long pause, a wake from rest
// mode) closed the app while FFmpeg ended its TLS session. Once ignored, such a write fails with EPIPE instead.
// Called first thing in main.
void ignoreBrokenPipes();

// PS4: when the app faults (bad memory access, illegal instruction, abort), appends where to
// /data/Playfin/crash.txt before the system closes it: the signal, the faulting address, the instruction and stack
// registers, the address the app is loaded at (an address minus it is the address in the executable) and the
// stack's words that point into the app's code. Raw kernel calls only. The fault then takes its normal course (the
// console's error screen). Elsewhere: nothing.
void recordCrashes();

}  // namespace playfin::core
