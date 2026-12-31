#include "age_internal.h"
#include "age/xox_image.h"

age_status_t age_xox_image_authenticate(
    struct age_core *core,
    const void *blob,
    size_t blob_size,
    struct age_xox_image_view *view_out)
{
    struct age_xox_image_view view;
    age_status_t status;

    if (!core || !blob || !view_out)
        return AGE_EINVAL;
    status = age_xox_image_parse(blob, blob_size, &view);
    if (status != AGE_OK)
        return status;
    /*
     * Signatures are optional: accept images without a signature section so
     * modules can be distributed directly. Verify only when the image carries
     * a signature and the host advertises verification support; verification
     * failures are always fatal and never skipped just because a signature is
     * present.
     */
    if (view.header->signature_size &&
        (core->host.capabilities & AGE_HOST_CAP_XOX_VERIFY) &&
        core->host.verify_xox_image) {
        status = core->host.verify_xox_image(
            core->host.context, blob, (size_t)view.header->signature_offset,
            view.signature, view.header->signature_size,
            &view.manifest->identity);
        if (status != AGE_OK)
            return status;
    }
    age_memcpy(view_out, &view, sizeof(*view_out));
    return AGE_OK;
}
