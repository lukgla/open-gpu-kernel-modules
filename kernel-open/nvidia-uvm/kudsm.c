#include "kudsm.h"
#include "acpi/actypes.h"
#include "asm/page.h"
#include "linux/build_bug.h"
#include "linux/fs.h"
#include "linux/kfifo.h"
#include "linux/mm.h"
#include "linux/mm_types.h"
#include "linux/printk.h"
#include "linux/spinlock.h"
#include "linux/stddef.h"
#include "nv-mm.h"
#include "nvstatus.h"
#include "nvstatuscodes.h"
#include "nvtypes.h"
#include "uvm_api.h"
#include "uvm_common.h"
#include "uvm_forward_decl.h"
#include "uvm_global.h"
#include "uvm_lock.h"
#include "uvm_processors.h"
#include "uvm_va_block.h"
#include "uvm_va_block_types.h"
#include "uvm_va_space.h"
#include "uvm_va_space_mm.h"
#include "vdso/page.h"

int kudsm_is_udsm_block(uvm_va_block_t* va_block);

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


static int kudsm_vm_insert_block_pages_to_swap_locked(uvm_va_block_t* va_block,uvm_page_mask_t* page_mask,swap_index swap_id){
    uvm_va_space_t* va_space = uvm_va_block_get_va_space(va_block);
    udsm_extension_t* udsm = &va_space->udsm;
    uvm_va_block_region_t va_block_region = kudsm_va_block_region_from_block(va_block);
    uvm_page_mask_t _tmp;
    uvm_page_mask_t *tmp = &_tmp;
    NV_STATUS status;

    UVM_ASSERT(uvm_mutex_is_locked(&va_block->lock));

    struct mm_struct *mm = uvm_va_space_mm_or_current_retain_lock(va_space);
    if(!mm){
        UVM_ERR_PRINT("KUDSM: MM aquire failed");
        return NV_ERR_GENERIC;
    }
     
    uvm_service_block_context_t *service_context= uvm_service_block_context_alloc(mm);
    if(!service_context){
        UVM_ERR_PRINT("KUDSM: service_context alloc failed");
        return NV_ERR_GENERIC;
    }

    // pages must be resident but not mapped

    uvm_page_mask_copy(&service_context->block_context->discard.make_resident_mask,page_mask);

    // check if resident, else migrate
    if(!uvm_page_mask_subset(page_mask, &va_block->cpu.resident)){
        uvm_va_block_retry_t va_block_retry;
        status = UVM_VA_BLOCK_RETRY_LOCKED(va_block,
            &va_block_retry,
            uvm_va_block_make_resident(va_block,
            &va_block_retry,
            service_context->block_context,
            UVM_ID_CPU,
            va_block_region,
            page_mask,
            NULL,
            UVM_MAKE_RESIDENT_CAUSE_API_MIGRATE)
        );
        
        if(status != NV_OK){
            nv_mmap_read_unlock(mm);
            goto out;
        }
    }

    // check if not mapped, else unmap
    uvm_page_mask_and(tmp, &va_block->cpu.pte_bits[UVM_PTE_BITS_CPU_READ], page_mask);
    if(!uvm_page_mask_empty(tmp)){
        status = uvm_va_block_unmap(va_block, service_context->block_context, UVM_ID_CPU, va_block_region, page_mask, NULL);
        if(status != NV_OK){
            nv_mmap_read_unlock(mm);
            goto out;
        }
    }


    // lock mm in write mode
        // get all pages and insert into vma (check if none existed there before)
        // VM_MIXEDMAP must be set on vma, no previous PTE entry must exist too
    
    int page_index;
    struct vm_area_struct *swap;

    swap = find_vma(mm, (unsigned long)udsm->swap.addr_start);
    if(!swap){
        UVM_ERR_PRINT("KUDSM: SWAP VMA not found");
        status = NV_ERR_GENERIC;
        nv_mmap_read_unlock(mm);
        goto out;
    }


    void* swap_start = kudsm_swap_block_address_from_id(udsm, swap_id);
    
    nv_mmap_read_unlock(mm);
    nv_mmap_write_lock(mm);

    if(!vma_flags_test(&swap->flags, VM_MIXEDMAP)){
        UVM_INFO_PRINT("KUDSM: SWAP VMA VM_MIXEDMAP missing, setting...");
        vma_flags_set(&swap->flags, VM_MIXEDMAP);
    }


    for_each_va_block_page_in_region_mask(page_index,page_mask,va_block_region){
        struct page *page = uvm_va_block_get_cpu_page(va_block, page_index);
        void* addr = kudsm_swap_page_in_block(swap_start, page_index);

        int err = vm_insert_page(swap,(unsigned long)addr,page);

        if(err && err != -ENOMEM){
            UVM_ERR_PRINT("vm_insert_page failed: addr=%#lx vma=%p vma->vm_start=%#lx vma->vm_end=%#lx vm_flags=%#lx page=%p page_count=%d ret=%d (%pe)\n",
                (unsigned long)addr,
                swap,
                swap->vm_start,
                swap->vm_end,
                swap->vm_flags,
                page,
                page_count(page),
                err,
                ERR_PTR(err));
            status = NV_ERR_ILLEGAL_ACTION;
            nv_mmap_write_unlock(mm);
            goto out;
        }else if (err == -ENOMEM) {
            nv_zap_vma_range(swap, (unsigned long)addr, PAGE_SIZE);
            UVM_INFO_PRINT("KUDSM: SWAP entry exist, zaping range, this can be problem with prefetching or logic");
            err = vm_insert_page(swap,(unsigned long)addr,page);
            if(err){
                status = NV_ERR_ILLEGAL_ACTION;
                nv_mmap_write_unlock(mm); 
                goto out;
            }
        }
        
    }
    nv_mmap_write_unlock(mm);

out:   
    uvm_service_block_context_free(service_context);


    return status;
}

static int kudsm_vm_remove_block_pages_from_swap_locked(uvm_va_block_t* va_block,uvm_page_mask_t* page_mask,swap_index swap_id){
    uvm_va_space_t* va_space = uvm_va_block_get_va_space(va_block);
    udsm_extension_t* udsm = &va_space->udsm;
    uvm_va_block_region_t va_block_region = kudsm_va_block_region_from_block(va_block);
    uvm_page_mask_t _tmp;
    uvm_page_mask_t *tmp = &_tmp;
    NV_STATUS status = NV_OK;

    UVM_ASSERT(uvm_mutex_is_locked(&va_block->lock));

    if(!uvm_page_mask_subset(page_mask, &va_block->udsm_locket_in_swap)){
        UVM_ERR_PRINT("KUDS: invalid swap unlock");
        return NV_ERR_ILLEGAL_ACTION;
    }

    struct mm_struct *mm = uvm_va_space_mm_or_current_retain_lock(va_space);
    if(!mm){
        UVM_ERR_PRINT("KUDS: MM get failed");
        return NV_ERR_GENERIC;
    }

    int page_index;
    struct vm_area_struct *swap;

    swap = find_vma(mm, (unsigned long)udsm->swap.addr_start);
    if(!swap){
        UVM_ERR_PRINT("KUDSM: SWAP VMA not found");
        status = NV_ERR_GENERIC;
        goto out;
    }

    void* swap_start = kudsm_swap_block_address_from_id(udsm, swap_id);
    
    for_each_va_block_page_in_region_mask(page_index,page_mask,va_block_region){
        void* addr = kudsm_swap_page_in_block(swap_start, page_index);
        nv_zap_vma_range(swap, (unsigned long)addr, PAGE_SIZE);
    }

    // mark them as resident
    uvm_page_mask_or(&va_block->udsm_resident, &va_block->udsm_resident, page_mask);
    // unmark them from swap lock, requests
    uvm_page_mask_andnot(&va_block->udsm_locket_in_swap, &va_block->udsm_locket_in_swap, page_mask);
    uvm_page_mask_andnot(&va_block->udsm_requested, &va_block->udsm_requested, page_mask);
    uvm_page_mask_andnot(&va_block->udsm_requested_write, &va_block->udsm_requested_write, page_mask);

out:
    nv_mmap_read_unlock(mm);
    return status;
}

int kudsm_api_map_block(UDSM_IOCTL_MAP_BLOCK_PARAMS* params, struct file *filp){
    uvm_va_space_t* va_space = uvm_va_space_get(filp);
    udsm_extension_t* udsm = &va_space->udsm;
    uvm_va_block_t* va_block = NULL;
    NV_STATUS status = NV_OK;
    uvm_page_mask_t pages = kudsm_pages_to_page_mask(&params->pages);
    
    uvm_va_space_down_read(va_space); // lock in read mode, this ensure that va_block reference will be valid until lock release

    // sanity check operation is done on valid range
    if(!kudsm_is_uva_address(udsm,params->block_addr)){
        status = NV_ERR_INVALID_PARAMETER;
        goto out_va_space;
    }

    if(uvm_page_mask_empty(&pages)){
        status = NV_ERR_INVALID_PARAMETER;
        goto out_va_space;
    }


    // check for suported types TODO: extend list
    if(!(params->block_mode == UDSM_PAGE_MODE_WAT)
        || FALSE
        ){ 
        UVM_ERR_PRINT("KUDSM: block mode not supported");
        status = NV_ERR_INVALID_PARAMETER;
        goto out_va_space;
    }

    // acqire block we will work on;
    status = uvm_va_block_find_create_managed(va_space, (NvU64)params->block_addr, &va_block);
    if(status != NV_OK){
        status = NV_ERR_MEMORY_ERROR;
        goto out_va_space;
    }
    uvm_mutex_lock(&va_block->lock);

    // first set/ validate block mode
    if(params->block_mode != va_block->udsm_block_mode){
        if(va_block->udsm_block_mode == UDSM_PAGE_MODE_UNSET){
            va_block->udsm_block_mode = params->block_mode;
        }
    }


    {

        uvm_page_mask_t tmp;
        // check if some pages marked for insertion are not already existing somewhere, we can only map non resident
        uvm_page_mask_andnot(&tmp, &pages, &va_block->udsm_resident);
        if(!uvm_page_mask_equal(&tmp, &pages)){
            pr_warn("KUDSM MAP: some pages requested to map are already mapped skipping");
            pages = tmp;
            if(uvm_page_mask_empty(&pages)){
                goto out_va_block;
            }
        }
        

        status = kudsm_vm_remove_block_pages_from_swap_locked(va_block, &pages, params->swap_id);
    }
out_va_block:
    uvm_mutex_unlock(&va_block->lock);
out_va_space:
    uvm_va_space_up_read(va_space); // unlock

    return status;
}


int kudsm_api_unmap_block(UDSM_IOCTL_UNMAP_BLOCK_PARAMS* params, struct file *filp){
    uvm_va_space_t* va_space = uvm_va_space_get(filp);
    udsm_extension_t* udsm = &va_space->udsm;
    uvm_va_block_t* va_block = NULL;
    NV_STATUS status = NV_OK;
    uvm_page_mask_t pages = kudsm_pages_to_page_mask(&params->pages);

    uvm_va_space_down_read(va_space); // lock in read mode;

    // sanity check operation is done on valid range
    if(!kudsm_is_uva_address(udsm,params->block_addr)){
        status = NV_ERR_INVALID_PARAMETER;
        goto out_va_space;
    }

    if(uvm_page_mask_empty(&pages)){
        status = NV_ERR_INVALID_PARAMETER;
        goto out_va_space;
    }

    // acqire block we will work on;
    status = uvm_va_block_find_create_managed(va_space, (NvU64)params->block_addr, &va_block);
    if(status != NV_OK){
        status = NV_ERR_MEMORY_ERROR;
        goto out_va_space;
    }

    uvm_mutex_lock(&va_block->lock);
    status = kudsm_vm_insert_block_pages_to_swap_locked(va_block, &pages, params->swap_index);
out_va_block:
    uvm_mutex_unlock(&va_block->lock);
out_va_space:
    uvm_va_space_up_read(va_space);

    return status;
};

int kudsm_api_unlock_swap(UDSM_IOCTL_UNLOCK_SWAP_BLOCK_PARAMS* params, struct file *filp){
    return 0;
}

int kudsm_is_udsm_block(uvm_va_block_t* va_block){
    uvm_va_space_t *va_space = uvm_va_block_get_va_space(va_block);
    if(!va_space->udsm.inited){
        return FALSE;
    }

    return va_block->start >= (NvU64)va_space->udsm.uva.addr_start && va_block->end <= (NvU64)va_space->udsm.uva.addr_end;
}

static void kudsm_request_missing_pages(uvm_va_block_t* va_block,uvm_page_mask_t* missing_pages){
    if(uvm_page_mask_empty(missing_pages)){
        return;
    }

    uvm_va_space_t* va_space = uvm_va_block_get_va_space(va_block);
    udsm_extension_t* udsm = &va_space->udsm;

    UDSM_IOCTL_POLL_PARAMS_UNION data;
    data.header.type = UDSM_IOCTL_POLL_REMOTE_FAULT_BLOCK;
    data.remote_fault_block.block_addr = (void*)va_block->start;
    data.remote_fault_block.faulted = kudsm_page_mask_to_pages(missing_pages);
    data.remote_fault_block.prefetch; // TODO:
    data.remote_fault_block.is_cpu = 1;
    data.remote_fault_block.with_write = 1;

    while(0 != kfifo_in_spinlocked(&udsm->udsm_pool_events, &data, 1, &udsm->udsm_pool_events_lock));
}



NV_STATUS kudsm_va_block_service_locked_extension(int is_cpu,uvm_va_block_t* va_block,uvm_service_block_context_t* service_context){
    uvm_processor_id_t new_residency;
    uvm_va_space_t *va_space = uvm_va_block_get_va_space(va_block);
    uvm_page_mask_t* tmp = &service_context->block_context->scratch_page_mask;
    uvm_page_mask_t* udsm_remote_missing_pages = &service_context->block_context->caller_page_mask;
    uvm_page_mask_t *udsm_valid_pages = &va_block->udsm_resident;
    uvm_page_mask_zero(udsm_remote_missing_pages);

    // extension not needed if not udsm block
    if(!kudsm_is_udsm_block(va_block)){
        return NV_OK;
    }

    // we cant sleep inside this function, we hold lock, for cpu fault sleeping need to be done faster,

    // do this for all processors 
    for_each_id_in_mask(new_residency, &service_context->resident_processors){
        // find the destinations that need to be serviced by udsm fetch system, and unmark them
        uvm_page_mask_t *new_residency_mask =&service_context->per_processor_masks[uvm_id_value(new_residency)].new_residency;
         
        // uvm_processor_mask_t *all_involved_processors = &service_context->block_context->make_resident.all_involved_processors;

        // filter out not udsm valid pages
        uvm_page_mask_andnot(tmp,new_residency_mask,udsm_valid_pages);
        // skip if no udsm pages
        if(uvm_page_mask_empty(tmp)){
            continue;
        }
        
        // add to all missing
        uvm_page_mask_or(udsm_remote_missing_pages,udsm_remote_missing_pages,tmp);

        // unmark them
        uvm_page_mask_andnot(new_residency_mask, new_residency_mask, tmp);

        // if all pages were udsm remove processor from the list
        if(uvm_page_mask_empty(new_residency_mask)){
            uvm_processor_mask_clear(&service_context->resident_processors,new_residency);
        }
    }

    kudsm_request_missing_pages(va_block, udsm_remote_missing_pages);

    return NV_OK;
}