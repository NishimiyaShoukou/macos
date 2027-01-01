// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dedicated BSD sysctl exports for conservative 120 <-> 60 Hz Auto-DRR.
// Kept separate from GaokunBacklightSysctl.c and GaokunRscSysctl.c for
// clean modularity and zero parallel-track merge overlap.
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/kauth.h>
#include <sys/errno.h>
#include <libkern/libkern.h>

extern unsigned gaokun_drr_get_mode(void);
extern int gaokun_drr_set_mode(unsigned mode);
extern int gaokun_drr_cfg_read(char *buf, size_t cap);
extern int gaokun_drr_cfg_write(const char *buf, size_t len);
extern int gaokun_drr_info_read(char *buf, size_t cap);

// Pull this object out of libGaokunEntry alongside GaokunAutoDrr.
int gaokun_auto_drr_sysctl_anchor(void);
int gaokun_auto_drr_sysctl_anchor(void) { return 0; }

// Never return EAGAIN inside sysctl (XNU retries EAGAIN indefinitely).
static int gaokun_drr_snapshot_out(struct sysctl_req *req, char *text, size_t capacity, int n) {
    if (n <= 0) return EBUSY;
    if ((size_t)n >= capacity) return EOVERFLOW;
    return SYSCTL_OUT(req, text, (size_t)n + 1u);
}

static int gaokun_drr_mode_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr && kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    int value = (int)gaokun_drr_get_mode(), changed = 0;
    const int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (error || !changed) return error;
    if (value < 0 || value > 2) return EINVAL;
    const int rc = gaokun_drr_set_mode((unsigned)value);
    if (rc == 0) return 0;
    return rc == -19 ? ENODEV : (rc == -16 ? EBUSY : EINVAL);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_drr, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_drr_mode_sysctl, "I",
            "Auto-DRR 120<->60 Hz mode: 0=off (default), 1=idle-only, 2=idle+Iris-video");

static int gaokun_drr_cfg_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr && kauth_cred_getuid(kauth_cred_get()) != 0) return EPERM;
    char cur[128];
    int n = gaokun_drr_cfg_read(cur, sizeof(cur));
    if (n <= 0 || (size_t)n >= sizeof(cur)) return EBUSY;
    cur[n] = '\0';
    const int outErr = SYSCTL_OUT(req, cur, (size_t)n + 1u);
    if (outErr || !req->newptr) return outErr;
    if (req->newlen == 0 || req->newlen >= sizeof(cur)) return EINVAL;
    char in[128];
    const int copyErr = SYSCTL_IN(req, in, req->newlen);
    if (copyErr) return copyErr;
    in[req->newlen] = '\0';
    const int rc = gaokun_drr_cfg_write(in, req->newlen);
    if (rc == 0) return 0;
    return rc == -19 ? ENODEV : EINVAL;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_drr_cfg, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
            NULL, 0, gaokun_drr_cfg_sysctl, "A",
            "Auto-DRR tuning: idle_ms=3000..10000 video_ms=1500..10000 cursor_wake=0|1 pen_hold_ms=3000..15000");

static int gaokun_drr_info_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    char text[512];
    const int n = gaokun_drr_info_read(text, sizeof(text));
    return gaokun_drr_snapshot_out(req, text, sizeof(text), n);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_drr_info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            NULL, 0, gaokun_drr_info_sysctl, "A",
            "Auto-DRR 120<->60 Hz state, switches, L0 fps, disarm status, and dwell seconds");
