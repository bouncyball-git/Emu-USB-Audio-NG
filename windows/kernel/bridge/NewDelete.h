/*++
Copyright (c) Microsoft Corporation.  All rights reserved.
    THIS CODE AND INFORMATION IS PROVIDED "AS IS" WITHOUT WARRANTY OF ANY
    KIND, EITHER EXPRESSED OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
    IMPLIED WARRANTIES OF MERCHANTABILITY AND/OR FITNESS FOR A PARTICULAR
    PURPOSE.
Module Name:
    NewDelete.h
Abstract:
    Contains overloaded placement new and delete operators
Environment:
    Kernel mode
--*/

/*****************************************************************************
 * ::new(POOL_FLAGS)
 *****************************************************************************
 * NOEXCEPT on both allocation forms, and it is not decoration: a new
 * expression only tests the allocator's result for NULL when the
 * allocator is declared non-throwing. Without it the compiler assumes
 * success and runs the constructor on whatever came back - on NULL under
 * pool exhaustion, a bugcheck (audit A10). With it, `new (...) T` yields
 * nullptr and the call sites' checks mean what they say.
 *****************************************************************************
 * New function for creating objects with a specified pool flags.
 */
PVOID operator new(
    _In_ size_t size,
    _In_ POOL_FLAGS poolFlags
) noexcept;

/*****************************************************************************
 * ::new(POOL_FLAGS, TAG)
 *****************************************************************************
 * New function for creating objects with specified pool flags and allocation tag.
 */
PVOID operator new(
    _In_ size_t size,
    _In_ POOL_FLAGS poolFlags,
    _In_ ULONG tag
) noexcept;

/*****************************************************************************
 * ::delete()
 *****************************************************************************
 * Delete function.
 */
void __cdecl operator delete(PVOID buffer);

/*****************************************************************************
 * ::delete()
 *****************************************************************************
 * Delete function.
 */
void __cdecl operator delete(PVOID buffer, ULONG tag);

void __cdecl operator delete[](PVOID pVoid, _In_ size_t cbSize);

void __cdecl operator delete(_Pre_maybenull_ __drv_freesMem(Mem) PVOID buffer, _In_ size_t cbSize);

void __cdecl operator delete[](_Pre_maybenull_ __drv_freesMem(Mem) PVOID buffer);

void __cdecl operator delete[](_Pre_maybenull_ __drv_freesMem(Mem) PVOID buffer, _In_ size_t cbSize);


