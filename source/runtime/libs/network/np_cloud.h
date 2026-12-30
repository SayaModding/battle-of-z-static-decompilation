/* Stand-in for the online tunnel, which is not part of this source release. */
#ifndef PS3RECOMP_NP_CLOUD_H
#define PS3RECOMP_NP_CLOUD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Always -1 in this release. */
int np_cloud_start(const char* url, uint16_t* local_port);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_NP_CLOUD_H */
