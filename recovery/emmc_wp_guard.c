/*
 * Runs in the recovery before anything is written.
 *
 * The boot loader write-protects devinfo until the next reset of the eMMC. The eMMC protects groups of 8 MiB, so the
 * start of the system partition is protected too, and an update package hangs on its first write. The protection can
 * still be there when the recovery starts; it is gone when the boot loader starts the recovery directly, which it does
 * when misc says "boot-recovery".
 *
 * Protected: restart the recovery once. Still protected after that: go on, and leave a line in the kernel log.
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/mmc/ioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/system_properties.h>
#include <unistd.h>

#define DISK "/dev/block/mmcblk0"
#define SYSTEM "/dev/block/by-name/system"
#define MISC "/dev/block/by-name/misc"
/* The vendor part of misc is 2 KiB to 16 KiB; Android itself does not use it here. */
#define MARK_OFFSET 8192
static const char kMark[16] = "tsv-wp-restart";

#define MMC_SEND_WRITE_PROT_TYPE 31
/* From linux/mmc/core.h, not exported: PRESENT | CRC | OPCODE (R1), ADTC command. */
#define FLAGS_R1_ADTC ((1 << 0) | (1 << 2) | (1 << 4) | (1 << 5))

/* The command is the first field of misc. */
static const char kBootRecovery[32] = "boot-recovery";

static void klog(const char *text) {
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);

    if (fd < 0) return;
    dprintf(fd, "emmc_wp_guard: %s\n", text);
    close(fd);
}

/* First sector of the system partition on the disk, 0 when unknown. */
static uint32_t system_start(void) {
    char dev[64], path[128];
    unsigned int start = 0;
    ssize_t n = readlink(SYSTEM, dev, sizeof(dev) - 1);
    FILE *f;

    if (n <= 0) return 0;
    dev[n] = 0;
    snprintf(path, sizeof(path), "/sys/class/block/%s/start", strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev);
    f = fopen(path, "re");
    if (!f) return 0;
    if (fscanf(f, "%u", &start) != 1) start = 0;
    fclose(f);
    return start;
}

/* 1 protected, 0 free, -1 not known. */
static int is_protected(uint32_t sector) {
    uint8_t reply[8] = {0};
    struct mmc_ioc_cmd cmd = {
        .opcode = MMC_SEND_WRITE_PROT_TYPE, .arg = sector, .flags = FLAGS_R1_ADTC, .blksz = sizeof(reply), .blocks = 1,
    };
    int fd = open(DISK, O_RDONLY | O_CLOEXEC), ret;

    if (fd < 0) return -1;
    mmc_ioc_cmd_set_data(cmd, reply);
    ret = ioctl(fd, MMC_IOC_CMD, &cmd);
    close(fd);
    /* Two bits per group; the group of the given sector is in the lowest two bits of the last byte. */
    return ret ? -1 : (reply[7] & 3) != 0;
}

static int mark_is_set(int fd) {
    char now[sizeof(kMark)] = {0};

    return pread(fd, now, sizeof(now), MARK_OFFSET) == sizeof(now) && !memcmp(now, kMark, sizeof(now));
}

static int write_mark(int fd, const char *mark) {
    return pwrite(fd, mark, sizeof(kMark), MARK_OFFSET) == sizeof(kMark) && !fsync(fd);
}

int main(void) {
    static const char none[sizeof(kMark)];
    uint32_t sector = system_start();
    int state = sector ? is_protected(sector) : -1;
    int misc = open(MISC, O_RDWR | O_CLOEXEC);

    if (state < 0) klog("write protection not readable");
    if (misc < 0) {
        klog("misc not available");
        return 1;
    }
    if (state != 1) {
        if (mark_is_set(misc)) write_mark(misc, none);
        if (!state) klog("system is writable");
    } else if (mark_is_set(misc)) {
        write_mark(misc, none);
        klog("system is still write-protected after a restart, an update will fail");
    } else if (!write_mark(misc, kMark)) {
        /* Without the mark this could restart for ever. */
        klog("system is write-protected, mark not written, no restart");
    } else if (pwrite(misc, kBootRecovery, sizeof(kBootRecovery), 0) != sizeof(kBootRecovery) || fsync(misc)) {
        write_mark(misc, none);
        klog("system is write-protected, command not written, no restart");
    } else {
        /* init keeps a command that is already there, such as an old "bootonce-bootloader": hence the write above. */
        klog("system is write-protected, restarting the recovery");
        close(misc);
        __system_property_set("sys.powerctl", "reboot,recovery");
        /* init waits for this program: it must end, or the restart is never handled. */
        return 0;
    }
    close(misc);
    return 0;
}
