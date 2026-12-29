#include <string.h>
#include "kernel/calls.h"
#include "kernel/ns.h"

#define PRCTL_SET_PDEATHSIG_ 1
#define PRCTL_GET_PDEATHSIG_ 2
#define PRCTL_GET_DUMPABLE_ 3
#define PRCTL_SET_DUMPABLE_ 4
#define PRCTL_GET_KEEPCAPS_ 7
#define PRCTL_SET_KEEPCAPS_ 8
#define PRCTL_SET_NAME_ 15
#define PRCTL_CAPBSET_READ_ 23
#define PRCTL_CAPBSET_DROP_ 24
#define PRCTL_GET_SECUREBITS_ 27
#define PRCTL_SET_NO_NEW_PRIVS_ 38
#define PRCTL_GET_NO_NEW_PRIVS_ 39
#define PRCTL_CAP_AMBIENT_ 47
#define CAP_AMBIENT_IS_SET_ 1
#define CAP_AMBIENT_RAISE_ 2
#define CAP_AMBIENT_LOWER_ 3
#define CAP_AMBIENT_CLEAR_ALL_ 4

int_t sys_prctl(dword_t option, addr_t arg2, addr_t arg3, addr_t arg4, addr_t arg5) {
    switch (option) {
        // codex starts every command through a child that asks for SIGTERM
        // when codex dies, and gave up on the command when this failed
        // ("Failed to create unified exec process: Invalid argument").
        case PRCTL_SET_PDEATHSIG_:
            STRACE("prctl(PR_SET_PDEATHSIG, %d)", arg2);
            if (arg2 >= NUM_SIGS)
                return _EINVAL;
            current->pdeath_signal = arg2;
            return 0;
        case PRCTL_GET_PDEATHSIG_: {
            STRACE("prctl(PR_GET_PDEATHSIG, %#llx)", (unsigned long long) arg2);
            int_t sig = current->pdeath_signal;
            return user_put(arg2, sig) ? _EFAULT : 0;
        }
        // Nothing dumps core here, but sftp-server, sshd and other hardened
        // programs set this at startup and exit when it fails.
        case PRCTL_GET_DUMPABLE_:
            STRACE("prctl(PR_GET_DUMPABLE)");
            return current->undumpable ? 0 : 1;
        case PRCTL_SET_DUMPABLE_:
            STRACE("prctl(PR_SET_DUMPABLE, %d)", arg2);
            if (arg2 > 1)
                return _EINVAL;
            current->undumpable = arg2 == 0;
            return 0;
        case PRCTL_SET_KEEPCAPS_:
            if (arg2 > 1)
                return _EINVAL;
            current->keepcaps = arg2;
            return 0;
        case PRCTL_GET_KEEPCAPS_:
            return current->keepcaps;
        // libcap finds out with this how many capabilities there are. With an
        // error for each it takes them for none, and PAM's pam_cap failed:
        // "su: System error" on Debian.
        case PRCTL_CAPBSET_READ_:
            if (arg2 > CAP_LAST_)
                return _EINVAL;
            return arg2 < 32 && ((ROOT_CAPS & ~current->dropped_caps) >> arg2 & 1);
        case PRCTL_CAPBSET_DROP_:
            if (!is_root_here())
                return _EPERM;
            if (arg2 > CAP_LAST_)
                return _EINVAL;
            if (arg2 < 32)
                current->dropped_caps |= 1u << arg2;
            return 0;
        case PRCTL_GET_SECUREBITS_:
            return 0;
        case PRCTL_CAP_AMBIENT_:
            // none are ever set
            if (arg2 == CAP_AMBIENT_CLEAR_ALL_)
                return arg3 == 0 ? 0 : _EINVAL;
            if (arg3 > CAP_LAST_)
                return _EINVAL;
            if (arg2 == CAP_AMBIENT_IS_SET_ || arg2 == CAP_AMBIENT_LOWER_)
                return 0;
            return arg2 == CAP_AMBIENT_RAISE_ ? _EPERM : _EINVAL;
        case PRCTL_SET_NAME_: {
            char name[16];
            if (user_read_string(arg2, name, sizeof(name) - 1))
                return _EFAULT;
            name[sizeof(name) - 1] = '\0';
            STRACE("prctl(PRCTL_SET_NAME, \"%s\")", name);
            strcpy(current->comm, name);
            return 0;
        }
        // bwrap (the sandbox of codex and flatpak), systemd and Chrome set
        // this before anything else and give up when it fails. Once set it
        // stays set; here it only turns off setuid/setgid on exec.
        case PRCTL_SET_NO_NEW_PRIVS_:
            STRACE("prctl(PR_SET_NO_NEW_PRIVS, %d)", arg2);
            if (arg2 != 1 || arg3 != 0 || arg4 != 0 || arg5 != 0)
                return _EINVAL;
            current->no_new_privs = true;
            return 0;
        case PRCTL_GET_NO_NEW_PRIVS_:
            STRACE("prctl(PR_GET_NO_NEW_PRIVS)");
            if (arg2 != 0 || arg3 != 0 || arg4 != 0 || arg5 != 0)
                return _EINVAL;
            return current->no_new_privs ? 1 : 0;
        default:
            STRACE("prctl(%#x)", option);
            return _EINVAL;
    }
}

#define ARCH_SET_GS_ 0x1001
#define ARCH_SET_FS_ 0x1002
#define ARCH_GET_FS_ 0x1003
#define ARCH_GET_GS_ 0x1004

int_t sys_arch_prctl(int_t code, addr_t addr) {
    STRACE("arch_prctl(%#x, %#llx)", code, (unsigned long long) addr);
#ifdef GUEST_X86_64
    switch (code) {
        case ARCH_SET_FS_:
            current->cpu.tls_ptr = addr;
            return 0;
        case ARCH_SET_GS_:
            current->cpu.gs_base = addr;
            return 0;
        case ARCH_GET_FS_:
            return user_put(addr, current->cpu.tls_ptr) ? _EFAULT : 0;
        case ARCH_GET_GS_:
            return user_put(addr, current->cpu.gs_base) ? _EFAULT : 0;
    }
#endif
    return _EINVAL;
}

#define REBOOT_MAGIC1 0xfee1dead
#define REBOOT_MAGIC2 672274793
#define REBOOT_MAGIC2A 85072278
#define REBOOT_MAGIC2B 369367448
#define REBOOT_MAGIC2C 537993216

#define REBOOT_CMD_CAD_OFF 0
#define REBOOT_CMD_CAD_ON 0x89abcdef

int_t sys_reboot(int_t magic, int_t magic2, int_t cmd) {
    STRACE("reboot(%#x, %d, %d)", magic, magic2, cmd);
    if (!superuser())
        return _EPERM;
    if (magic != (int) REBOOT_MAGIC1 ||
            (magic2 != REBOOT_MAGIC2 &&
             magic2 != REBOOT_MAGIC2A &&
             magic2 != REBOOT_MAGIC2B &&
             magic2 != REBOOT_MAGIC2C))
        return _EINVAL;

    switch (cmd) {
        case REBOOT_CMD_CAD_ON:
        case REBOOT_CMD_CAD_OFF:
            return 0;
        default:
            return _EPERM;
    }
}
