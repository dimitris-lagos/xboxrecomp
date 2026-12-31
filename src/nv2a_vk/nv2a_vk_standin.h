/* Stand-ins for functions of a library that may not be linked in: the linker
 * takes <name>_none only when nothing else defines <name>. */
#ifndef NV2A_VK_STANDIN_H
#define NV2A_VK_STANDIN_H

#if defined(_MSC_VER)
#  define NV2A_VK_STANDIN(ret, name, args) \
    __pragma(comment(linker, "/alternatename:" #name "=" #name "_none"))
#else
#  define NV2A_VK_STANDIN(ret, name, args) \
    extern "C" ret name args __attribute__((weak, alias(#name "_none")));
#endif

#endif
