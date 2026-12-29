#ifndef IROH_NGTCP2_CONFIG_H
#define IROH_NGTCP2_CONFIG_H

#if defined(_WIN32)
#  if defined(_MSC_VER)
#    include <BaseTsd.h>
typedef SSIZE_T ssize_t;
#  endif
#  define HAVE_DECL_BE64TOH 0
#  define HAVE_DECL_BSWAP_64 0
#else
#  define HAVE_ARPA_INET_H 1
#  define HAVE_NETINET_IN_H 1
#  define HAVE_NETINET_IP_H 1
#  define HAVE_UNISTD_H 1
#  if defined(__EMSCRIPTEN__)
#    define HAVE_ENDIAN_H 1
#    define HAVE_BYTESWAP_H 1
#    define HAVE_DECL_BE64TOH 1
#    define HAVE_DECL_BSWAP_64 1
#  elif defined(__linux__)
#    define HAVE_ENDIAN_H 1
#    define HAVE_BYTESWAP_H 1
#    define HAVE_DECL_BE64TOH 1
#    define HAVE_DECL_BSWAP_64 1
#  else
#    define HAVE_DECL_BE64TOH 0
#    define HAVE_DECL_BSWAP_64 0
#  endif
#endif

#endif /* IROH_NGTCP2_CONFIG_H */
