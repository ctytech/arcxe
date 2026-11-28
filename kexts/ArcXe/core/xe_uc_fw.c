// SPDX-License-Identifier: MIT
/*
 * GuC firmware image checks. Ported from Linux v6.12 drivers/gpu/drm/xe/xe_uc_fw.c (parse_css_header,
 * guc_read_css_info, xe_uc_fw_check_version_requirements), Copyright (c) 2022 Intel Corporation.
 *
 * Pure functions of the file's bytes: the host tests run them on the real dg2_guc_70.bin.
 */
#include "xe_core.h"
#include "xe_uc_fw_abi.h"

#define GUC_VER(maj, min, pat)  (((u32)(maj) << 16) | ((u32)(min) << 8) | (u32)(pat))

/* The firmware interface in vendor/linux (v6.12) is that of GuC 70.29.2; Linux refuses anything older. */
#define GUC_WANTED_MAJOR    70
#define GUC_MIN_MINOR       29
#define GUC_MIN_PATCH       2

int xe_uc_fw_parse_css(const void *data, size_t size, struct xe_uc_fw *fw, const char **why)
{
    const struct uc_css_header *css = data;
    u64 hdr_dw, need;

    if (size < sizeof(*css)) {
        *why = "file is shorter than a CSS header";
        return -XE_ENOEXEC;
    }

    /* The header's own size field counts the CSS header and the key, modulus and exponent that follow the code. */
    hdr_dw = (u64)css->key_size_dw + css->modulus_size_dw + css->exponent_size_dw;
    if (css->header_size_dw < hdr_dw || (css->header_size_dw - hdr_dw) * sizeof(u32) != sizeof(*css)) {
        *why = "CSS header size fields do not add up";
        return -XE_EPROTO;
    }
    if (css->size_dw < css->header_size_dw) {
        *why = "CSS total size is smaller than its header";
        return -XE_EPROTO;
    }

    fw->css_offset = 0;
    fw->ucode_size = (css->size_dw - css->header_size_dw) * sizeof(u32);
    fw->rsa_size = css->key_size_dw * sizeof(u32);

    /* At least the header, the code and the signature must be in the file. */
    need = (u64)sizeof(*css) + fw->ucode_size + fw->rsa_size;
    if (size < need) {
        *why = "file is shorter than header + code + signature";
        return -XE_ENOEXEC;
    }

    fw->release.major = (u16)FIELD_GET(CSS_SW_VERSION_UC_MAJOR, css->sw_version);
    fw->release.minor = (u16)FIELD_GET(CSS_SW_VERSION_UC_MINOR, css->sw_version);
    fw->release.patch = (u16)FIELD_GET(CSS_SW_VERSION_UC_PATCH, css->sw_version);
    fw->compat.major = (u16)FIELD_GET(CSS_SW_VERSION_UC_MAJOR, css->submission_version);
    fw->compat.minor = (u16)FIELD_GET(CSS_SW_VERSION_UC_MINOR, css->submission_version);
    fw->compat.patch = (u16)FIELD_GET(CSS_SW_VERSION_UC_PATCH, css->submission_version);
    fw->private_data_size = css->private_data_size;
    *why = "ok";
    return 0;
}

int xe_guc_fw_check_version(const struct xe_uc_fw *fw, const char **why)
{
    if (fw->release.major != GUC_WANTED_MAJOR) {
        *why = "GuC major version is not 70: its host interface differs from the one this driver speaks";
        return -XE_ENOEXEC;
    }
    if (GUC_VER(fw->release.major, fw->release.minor, fw->release.patch) <
        GUC_VER(GUC_WANTED_MAJOR, GUC_MIN_MINOR, GUC_MIN_PATCH)) {
        *why = "GuC is older than 70.29.2";
        return -XE_EINVAL;
    }
    /* The boot ROM takes the signature either from 64 scratch registers (256 bytes) or from memory (larger). */
    if (fw->rsa_size < 256) {
        *why = "GuC signature is shorter than 256 bytes";
        return -XE_ENOEXEC;
    }
    *why = "ok";
    return 0;
}
