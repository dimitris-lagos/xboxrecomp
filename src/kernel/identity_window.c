/* The identity window (XBOXRECOMP_IDENTITY_LAYOUT): the first section of an
 * executable based at 0x10000, zero-fill, from 0x11000 up to 0x10000000.
 *
 * Windows maps the executable before anything else of the process exists, so
 * the environment, the process parameters, the main thread's stack, the
 * heaps and the NLS tables all go above the image. The guest's addresses
 * 0x10000..0x10000000 are then the image's own memory: guest RAM, the
 * guest's pool and the main thread's TIB live at their guest addresses, and
 * xbox_MemoryLayoutInit (identity_layout_init) takes them from here instead
 * of mapping a view.
 *
 * MSVC lays code sections out before data, in the order it first meets them.
 * So the zero-fill array is merged into a code section of its own (".idwin",
 * which exists only through the never-called anchor below; /OPT:REF drops
 * it), and this object is handed to the linker before any other: CMake links
 * it as the first item of the xboxrecomp interface, ahead of the game's
 * objects and of any thunk object. The merged section keeps no file data, so
 * the executable is its usual size, and the program's own code starts at
 * 0x10000000. The runtime checks the result at start and stops with a
 * message if the window is not the image's.
 *
 * Built as an object library, without /GL (code generated at link time
 * would come later than this), with /Gy (the anchor a COMDAT /OPT:REF can
 * drop). */
#if defined(RECOMP_IDENTITY_LAYOUT) && defined(_MSC_VER) && defined(_M_IX86)

#pragma code_seg(".idwin")
__declspec(noinline) void xbr_identity_window_anchor(void) { }
#pragma code_seg()

#pragma bss_seg(".idbss")
char xbr_identity_window[0x10000000 - 0x11000];
#pragma bss_seg()

#pragma comment(linker, "/MERGE:.idbss=.idwin")

#else
/* Nothing outside the identity layout; ISO C wants a declaration. */
typedef int xbr_identity_window_unused;
#endif
