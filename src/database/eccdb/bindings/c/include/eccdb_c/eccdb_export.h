/* SPDX-License-Identifier: MulanPSL-2.0 */
#ifndef ECCDB_C_EXPORT_H
#define ECCDB_C_EXPORT_H

#include <stdint.h>

#if defined(_WIN32)
#ifdef ECCDB_C_BUILD
#define ECCDB_C_API __declspec(dllexport)
#else
#define ECCDB_C_API __declspec(dllimport)
#endif
#elif defined(__GNUC__)
#define ECCDB_C_API __attribute__((visibility("default")))
#else
#define ECCDB_C_API
#endif

#define ECCDB_C_ABI_MAJOR 1
#define ECCDB_C_ABI_MINOR 0

#ifdef __cplusplus
extern "C" {
#endif

/* The major version occupies the upper 16 bits and the minor the lower 16. */
ECCDB_C_API uint32_t eccdb_abi_version(void);

#ifdef __cplusplus
}
#endif
#endif
