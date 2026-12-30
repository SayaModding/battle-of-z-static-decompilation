/* The online tunnel is not part of this source release. This stand-in keeps the
 * runtime building: a wss:// PSNR_SERVER always fails and the game stays offline. */
#include "np_cloud.h"

int np_cloud_start(const char* url, uint16_t* local_port)
{
    (void)url;
    (void)local_port;
    return -1;
}
