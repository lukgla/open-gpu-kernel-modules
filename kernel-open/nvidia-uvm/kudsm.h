#ifndef UDSM_H
#define UDSM_H
#include <linux/fs.h>
#include <linux/kfifo.h>

#include "../../../../../api/include/udsm/udsm_ioctl.h"
#include "linux/spinlock_types.h"
#include "nvstatus.h"
#include "uvm_forward_decl.h"
#include "uvm_lock.h"
#include "uvm_va_block_types.h"

#define KUDSM_IOCTL_EXTENSION_NOT_HANDLED -256
int kudsm_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);

#define KUDSM_IOCTL_EXTENSION(flip, cmd, arg) {\
        int err = kudsm_ioctl(flip, cmd, arg);\
        if(KUDSM_IOCTL_EXTENSION_NOT_HANDLED != err ){\
            return err;\
        }\
    }

typedef struct {
    int inited;
    addr_range swap;
    addr_range uva;

    DECLARE_KFIFO(udsm_pool_events,UDSM_IOCTL_POLL_PARAMS_UNION,64);
    spinlock_t udsm_pool_events_lock;
} udsm_extension_t;

int kudsm_api_init(UDSM_IOCTL_INIT_PARAMS *params, struct file *filp);
int kudsm_api_deinit(UDSM_IOCTL_DEINIT_PARAMS* params, struct file *filp);
int kudsm_api_poll(UDSM_IOCTL_POLL_PARAMS* params, struct file *filp);
int kudsm_api_map_block(UDSM_IOCTL_MAP_BLOCK_PARAMS* params, struct file *filp);
int kudsm_api_unmap_block(UDSM_IOCTL_UNMAP_BLOCK_PARAMS* params, struct file *filp);
int kudsm_api_unlock_swap(UDSM_IOCTL_UNLOCK_SWAP_BLOCK_PARAMS* params, struct file *filp);

/*
 * @brief extension function for udsm block, removes non local pages from transfer (block context(new residency; read replication))
 * 
 * @param is_cpu - the targeted processor is cpu, it will loop endlesly untill done, return more processing required if there is only one page and it dont exist
 * @param va_block - block in question
 * @param service_context - context of processing, all variables in form of heap object to minialize allocations
 */
NV_STATUS kudsm_va_block_service_locked_extension(int is_cpu,uvm_va_block_t* va_block,uvm_service_block_context_t* service_context);

#endif // UDSM_H