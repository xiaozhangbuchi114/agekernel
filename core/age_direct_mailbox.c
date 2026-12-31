#include "age/direct_mailbox.h"

#include "age/kernel_task.h"

static bool age_direct_mailbox_valid_context(
    const struct age_direct_mailbox_context *context)
{
    return context && context->profile && context->phys_read &&
           context->read_virtual && context->write_virtual &&
           context->dispatch && context->request_buffer &&
           context->response_buffer && context->request_capacity &&
           context->response_capacity &&
           context->request_capacity <= AGE_DIRECT_MAX_TRANSFER &&
           context->response_capacity <= AGE_DIRECT_MAX_TRANSFER;
}

static bool age_direct_mailbox_range_valid(uint64_t virtual_address,
                                            uint32_t size)
{
    return size && virtual_address &&
           virtual_address <= UINT64_MAX - (uint64_t)size;
}

age_status_t age_direct_mailbox_poll(
    const struct age_direct_mailbox_context *context)
{
    struct age_kernel_process process;
    struct age_direct_mailbox mailbox;
    const char *comm;
    uint64_t mailbox_va;
    void *virtual_context;
    size_t response_size = 0;
    age_status_t status;

    if (!age_direct_mailbox_valid_context(context))
        return AGE_EINVAL;
    comm = context->task_comm ? context->task_comm : AGE_DIRECT_TASK_COMM;
    mailbox_va = context->mailbox_va ? context->mailbox_va :
                 AGE_DIRECT_MAILBOX_VA;
    virtual_context = context->virtual_context ? context->virtual_context :
                      context->dispatch_context;
    if (mailbox_va > UINT64_MAX - sizeof(mailbox))
        return AGE_EINVAL;
    status = age_kernel_find_process_by_comm(
        context->profile, context->phys_read, context->phys_context,
        comm, &process);
    if (status != AGE_OK)
        return status;
    status = context->read_virtual(
        virtual_context, process.pgd_pa, mailbox_va,
        &mailbox, sizeof(mailbox));
    if (status != AGE_OK)
        return status;
    if (mailbox.magic != AGE_DIRECT_MAILBOX_MAGIC ||
        mailbox.version != AGE_DIRECT_MAILBOX_VERSION)
        return AGE_EINVAL;
    if (mailbox.state != AGE_IPC_REQUEST)
        return AGE_OK;
    if (mailbox.request_size > context->request_capacity ||
        mailbox.response_capacity > context->response_capacity ||
        (mailbox.request_size &&
         !age_direct_mailbox_range_valid(mailbox.request_va,
                                          mailbox.request_size)) ||
        (mailbox.response_capacity &&
         !age_direct_mailbox_range_valid(mailbox.response_va,
                                          mailbox.response_capacity))) {
        mailbox.status = AGE_EINVAL;
        mailbox.response_size = 0;
        mailbox.state = AGE_IPC_RESPONSE;
        (void)context->write_virtual(
            virtual_context, process.pgd_pa, mailbox_va,
            &mailbox, sizeof(mailbox));
        return AGE_OK;
    }

    mailbox.state = AGE_IPC_PROCESSING;
    status = context->write_virtual(
        virtual_context, process.pgd_pa, mailbox_va,
        &mailbox, sizeof(mailbox));
    if (status != AGE_OK)
        return status;

    status = AGE_OK;
    if (mailbox.request_size) {
        status = context->read_virtual(
            virtual_context, process.pgd_pa,
            mailbox.request_va, context->request_buffer,
            mailbox.request_size);
    }
    if (status == AGE_OK) {
        status = context->dispatch(
            context->dispatch_context, mailbox.opcode,
            context->request_buffer, mailbox.request_size,
            context->response_buffer, mailbox.response_capacity,
            &response_size);
        if (response_size > context->response_capacity)
            status = AGE_ENOSPC;
    }
    if (status == AGE_OK && response_size) {
        status = context->write_virtual(
            virtual_context, process.pgd_pa,
            mailbox.response_va, context->response_buffer, response_size);
    }
    mailbox.status = status;
    mailbox.response_size = status == AGE_OK ? (uint32_t)response_size : 0U;
    mailbox.state = AGE_IPC_RESPONSE;
    return context->write_virtual(
        virtual_context, process.pgd_pa, mailbox_va,
        &mailbox, sizeof(mailbox));
}
