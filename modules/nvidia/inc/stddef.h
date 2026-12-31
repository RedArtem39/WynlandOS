/* for NVIDIA's headers: the kernel has no C library */
#pragma once
#include <wynland/types.h>
#define offsetof(t, m) __builtin_offsetof(t, m)
