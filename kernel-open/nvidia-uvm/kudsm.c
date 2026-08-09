#include "kudsm.h"
#include "linux/build_bug.h"
#include "linux/kfifo.h"
#include "linux/printk.h"
#include "linux/spinlock.h"
#include "nvstatus.h"
#include "nvstatuscodes.h"
#include "nvtypes.h"
#include "uvm_api.h"
#include "uvm_forward_decl.h"
#include "uvm_processors.h"
#include "uvm_va_block.h"
#include "uvm_va_block_types.h"
#include "uvm_va_space.h"
#include "vdso/page.h"
#include "uvm_va_range.h"

int kudsm_ioctl(struct file *filp, unsigned int cmd, unsigned long arg){
    switch (cmd) {
        UVM_ROUTE_CMD_STACK_INIT_CHECK(UDSM_IOCTL_INIT,             kudsm_api_init)
        UVM_ROUTE_CMD_STACK_INIT_CHECK(UDSM_IOCTL_DEINIT,           kudsm_api_deinit)
        UVM_ROUTE_CMD_STACK_INIT_CHECK(UDSM_IOCTL_POLL,             kudsm_api_poll)
        UVM_ROUTE_CMD_STACK_INIT_CHECK(UDSM_IOCTL_MAP_BLOCK,        kudsm_api_map_block);
        UVM_ROUTE_CMD_STACK_INIT_CHECK(UDSM_IOCTL_UNMAP_BLOCK,      kudsm_api_unmap_block);
        UVM_ROUTE_CMD_STACK_INIT_CHECK(UDSM_IOCTL_UNLOCK_SWAP_BLOCK,kudsm_api_unlock_swap);
    }
    return KUDSM_IOCTL_EXTENSION_NOT_HANDLED;
}


int kudsm_api_init(UDSM_IOCTL_INIT_PARAMS *params, struct file *filp){
    uvm_va_space_t* va_space = uvm_va_space_get(filp);
    udsm_extension_t* udsm = &va_space->udsm;

    udsm->swap = params->udsm_swap;
    udsm->uva = params->udsm_mem;
    
    INIT_KFIFO(udsm->udsm_pool_events);
    spin_lock_init(&udsm->udsm_pool_events_lock);
    
    udsm->inited = 1;

    return NV_OK;
}

int kudsm_api_deinit(UDSM_IOCTL_DEINIT_PARAMS* params, struct file *filp){
    uvm_va_space_t* va_space = uvm_va_space_get(filp);
    udsm_extension_t* udsm = &va_space->udsm;

    udsm->inited = 0;
    return NV_OK;
};

int kudsm_api_poll(UDSM_IOCTL_POLL_PARAMS* params, struct file *filp){
    uvm_va_space_t* va_space = uvm_va_space_get(filp);
    udsm_extension_t* udsm = &va_space->udsm;

    if(!kfifo_out_spinlocked(&udsm->udsm_pool_events, &params->data, 1,&udsm->udsm_pool_events_lock)){
        // kfifo is empty
        return NV_ERR_BUSY_RETRY;
    };

    params->is_more = !kfifo_is_empty_spinlocked(&udsm->udsm_pool_events, &udsm->udsm_pool_events_lock);
    
    return NV_OK;
};

static int kudsm_is_uva_address(udsm_extension_t* udsm, void* addr){
    return udsm->uva.addr_start <= addr && udsm->uva.addr_end > addr;
}

static int kudsm_is_swap_address(udsm_extension_t* udsm, void* addr){
    return udsm->swap.addr_start <= addr && udsm->swap.addr_end > addr;
}

static void* kudsm_swap_block_address_from_id(udsm_extension_t* udsm, swap_index swap_id){
    return udsm->swap.addr_start + ((NvU32)swap_id * PAGE_SIZE * PAGES_PER_BLOCK);
}

static void* kudsm_swap_page_in_block(void* swap_addr, int page_nr){
    return swap_addr + (page_nr * PAGE_SIZE);
}

// uvm_va_space_cpu_fault
// uvm_va_block_cpu_fault
// block_cpu_fault_locked
    // uvm_va_block_select_residency
    // uvm_va_block_service_locked *
        // uvm_va_block_service_copy
            // uvm_va_block_make_resident_copy
                // block_populate_pages
                    // uvm_va_block_populate_pages_gpu
                    // block_populate_pages_cpu
                        // block_alloc_cpu_chunk
                        // uvm_va_block_chunk_region
                        // block_add_cpu_chunk
                // block_copy_resident_pages
            // uvm_tracker_wait()
        // uvm_va_block_service_finish

static uvm_page_mask_t kudsm_pages_to_page_mask(blockbits* bits){
    __static_assert(sizeof(uvm_page_mask_t) == sizeof(blockbits), "kudsm_pages_to_page_mask cast failed");
    return *(uvm_page_mask_t*)(bits);
};


static blockbits kudsm_page_mask_to_pages(uvm_page_mask_t* bits){
    __static_assert(sizeof(uvm_page_mask_t) == sizeof(blockbits), "kudsm_pages_to_page_mask cast failed");
    return *(blockbits*)(bits);
};

static int kudsm_update_residency_checked(uvm_page_mask_t* mask){
    // int nid = /* get local numa*/    
    uvm_page_mask_t tmp = *mask;
    // uvm_va_block_chunk

    // size_t index = node_to_index(nid);
    //         UVM_ASSERT(block->cphu.node_state[index]);

    //         uvm_va_block_cpu_node_state_t * node_state= block->cpu.node_state[index];
    //         UVM_ASSERT(node_state);
    //         UVM_ASSERT(uvm_page_mask_subset(mask, &node_state->allocated));
    //         uvm_page_mask_or(&node_state->resident, &node_state->resident, mask);
    //         uvm_page_mask_or(&va_block->cpu.resident, &va_block->cpu.resident, mask);
    return 0;
}

int kudsm_api_map_block(UDSM_IOCTL_MAP_BLOCK_PARAMS* params, struct file *filp){
    uvm_va_space_t* va_space = uvm_va_space_get(filp);
    udsm_extension_t* udsm = &va_space->udsm;
    uvm_va_block_t* va_block = NULL;
    uvm_va_range_managed_t* va_range = NULL;
    NV_STATUS status;
    uvm_page_mask_t pages = kudsm_pages_to_page_mask(&params->pages);
    
    uvm_va_space_down_read(va_space); // lock in read mode;

    // sanity check operation is done on valid range
    if(!kudsm_is_uva_address(udsm,params->block_addr)){
        uvm_va_space_up_read(va_space); // unlock
        return NV_ERR_INVALID_PARAMETER;
    }

    // acqire block we will work on;
    status = uvm_va_block_find_create_managed(va_space, (NvU64)params->block_addr, &va_block);
    if(status != NV_OK){
        uvm_va_space_up_read(va_space); // unlock
        return NV_ERR_MEMORY_ERROR;
    }

        uvm_page_mask_t tmp;

    // check if some pages marked for insertion are not already existing somewhere, we can only map non resident
    uvm_page_mask_andnot(&tmp, &pages, &va_block->udsm_resident);
    
    if(!uvm_page_mask_equal(&tmp, &pages)){
        pr_warn("KUDSM MAP: some pages requested to map are already mapped skipping");
        pages = tmp;
    }

    if(uvm_page_mask_empty(&pages)){
        uvm_va_space_up_read(va_space); // unlock
        return NV_ERR_INVALID_PARAMETER;
    }

    if(params->block_mode == UDSM_PAGE_MODE_WAT){ // check for suported types TODO: extend list

    }else{ // if not suported end
        uvm_va_space_up_read(va_space); // unlock
        return NV_ERR_INVALID_PARAMETER;
    }
    va_range = va_block->managed_range;
    // va_range->vma_wrapper->vma->vm_mm;
    // uvm_record_lock_mmap_lock_read(vma->vm_mm);

    uvm_mutex_lock(&va_block->lock);

// block_populate_pages_cpu()

    // That is, there must be a reference held on the vma's vm_mm, and
    // vm_mm->mmap_lock is held in at least read mode. Note that current->mm
    // might not be vma->vm_mm.

    uvm_mutex_unlock(&va_block->lock);


    uvm_va_space_up_read(va_space); // unlock


    return 0;
}
int kudsm_api_unmap_block(UDSM_IOCTL_UNMAP_BLOCK_PARAMS* params, struct file *filp){
    
    // if(params.)

    // uvm_va_block_make_resident()


    return NV_OK;
};
int kudsm_api_unlock_swap(UDSM_IOCTL_UNLOCK_SWAP_BLOCK_PARAMS* params, struct file *filp){
    return 0;
}


void kudsm_va_block_service_locked_extension(int is_cpu,uvm_va_block_t* va_block,uvm_service_block_context_t* service_context){
    uvm_processor_id_t new_residency;
    uvm_va_space_t *va_space = uvm_va_block_get_va_space(va_block);
    uvm_page_mask_t* tmp = &service_context->block_context->scratch_page_mask;
    
    uvm_page_mask_t* udsm_missing;

    // do this for all processors 
    for_each_id_in_mask(new_residency, &service_context->resident_processors){
        // find the destinations that need to be serviced by udsm fetch system, and unmark them
        uvm_page_mask_t *new_residency_mask =&service_context->per_processor_masks[uvm_id_value(new_residency)].new_residency;
        uvm_page_mask_t *did_migrate_mask = &service_context->block_context->make_resident.pages_changed_residency;
        uvm_page_mask_t *caller_page_mask = &service_context->block_context->caller_page_mask;
        uvm_page_mask_t *udsm_valid_pages = &va_block->udsm_resident;
         
        uvm_processor_mask_t *all_involved_processors =
        &service_context->block_context->make_resident.all_involved_processors;
        // TODO change for pass and request
        // get udsm pages from subset

        // filter out not udsm valid pages
        uvm_page_mask_andnot(tmp,new_residency_mask,udsm_valid_pages);
        uvm_page_mask_or(udsm_missing,udsm_missing,tmp);


        uvm_page_mask_andnot(tmp, &service_context->block_context->make_resident.copy_resident_pages_mask,&va_block->udsm_resident);

        // skip if no udsm pages
        if(uvm_page_mask_empty(tmp)){
            break;
        }

        // remove udsm pages from the list
        uvm_page_mask_andnot(new_residency_mask, new_residency_mask, tmp);

        // if all pages were udsm remove processor from the list
        if(uvm_page_mask_empty(new_residency_mask)){
            uvm_processor_mask_clear(&service_context->resident_processors,new_residency);
        }


    }
}