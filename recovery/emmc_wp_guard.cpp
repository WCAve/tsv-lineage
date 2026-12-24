// SPDX-License-Identifier: Apache-2.0
/*
 * Runs in the recovery before anything is written.
 *
 * The stock boot loader write-protects devinfo until the next reset of the eMMC. The eMMC protects groups of 8 MiB, so
 * the start of the system partition is protected too, and an update package hangs on its first write.
 *
 * The boot loader does not do this when misc says "boot-recovery": it then starts the recovery directly. After fastboot
 * misc still says "bootonce-bootloader", and the recovery is started through lk2nd, with the protection on. So when the
 * start of system is protected: write "boot-recovery" and restart, once.
 */
#include <fcntl.h>
#include <linux/hdreg.h>
#include <linux/mmc/ioctl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <bootimg.h>

#define DISK "/dev/block/mmcblk0"
#define SYSTEM "/dev/block/by-name/system"
#define RECOVERY "/dev/block/by-name/recovery"
#define MISC "/dev/block/by-name/misc"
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
static uint32_t system_start() {
    struct hd_geometry geo = {};
    int fd = open(SYSTEM, O_RDONLY | O_CLOEXEC);

    if (fd < 0) return 0;
    if (ioctl(fd, HDIO_GETGEO, &geo)) geo.start = 0;
    close(fd);
    return geo.start;
}

/* 1 protected, 0 free, -1 not known. */
static int is_protected(uint32_t sector) {
    uint8_t reply[8] = {};
    struct mmc_ioc_cmd cmd = {};
    int fd = open(DISK, O_RDONLY | O_CLOEXEC), ret;

    if (fd < 0) return -1;
    cmd.opcode = MMC_SEND_WRITE_PROT_TYPE;
    cmd.arg = sector;
    cmd.flags = FLAGS_R1_ADTC;
    cmd.blksz = sizeof(reply);
    cmd.blocks = 1;
    mmc_ioc_cmd_set_data(cmd, reply);
    ret = ioctl(fd, MMC_IOC_CMD, &cmd);
    close(fd);
    /* Two bits per group; the group of the given sector is in the lowest two bits of the last byte. */
    return ret ? -1 : (reply[7] & 3) != 0;
}

/*
 * The restart starts the recovery partition. After "fastboot boot" that can be another recovery, for example of the
 * factory. Boot loaders only add to the command line of an image, so a recovery whose command line is part of the one
 * this kernel got is taken as ours. Another build with the same command line counts as ours too.
 */
static int same_recovery_on_disk() {
    struct boot_img_hdr_v0 header;
    char image[sizeof(header.cmdline) + 1] = {}, line[4096] = {};
    int fd = open(RECOVERY, O_RDONLY | O_CLOEXEC);
    uint8_t der[2] = {};
    uint64_t page, end;
    ssize_t n;

    if (fd < 0) return 0;
    n = pread(fd, &header, sizeof(header), 0);
    if (n != sizeof(header) || memcmp(header.magic, BOOT_MAGIC, BOOT_MAGIC_SIZE) || !header.page_size) {
        close(fd);
        return 0;
    }
    /* The stock boot loader starts a signed image. The signature (DER) follows the last page of the image. */
    page = header.page_size;
    end = page * (1 + (header.kernel_size + page - 1) / page + (header.ramdisk_size + page - 1) / page +
                  (header.second_size + page - 1) / page);
    n = pread(fd, der, sizeof(der), end);
    close(fd);
    if (n != sizeof(der) || der[0] != 0x30 || der[1] != 0x82) return 0;
    memcpy(image, header.cmdline, sizeof(header.cmdline));
    fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    n = read(fd, line, sizeof(line) - 1);
    close(fd);
    return n > 0 && image[0] && strstr(line, image) != NULL;
}

int main() {
    char command[32] = {};
    uint32_t sector = system_start();
    int state = sector ? is_protected(sector) : -1;
    int misc;

    if (state < 0) klog("write protection not readable");
    if (state != 1) return 0;
    if (!same_recovery_on_disk()) {
        klog("system is write-protected, no signed recovery with this command line on the disk, no restart");
        return 0;
    }
    misc = open(MISC, O_RDWR | O_CLOEXEC);
    if (misc < 0 || pread(misc, command, sizeof(command), 0) != sizeof(command)) {
        klog("system is write-protected, misc not readable, no restart");
    } else if (!strncmp(command, "boot-", 5)) {
        /* The boot loader has seen this command already: another restart does not help. */
        klog("system is write-protected, an update will fail");
    } else if (pwrite(misc, kBootRecovery, sizeof(kBootRecovery), 0) != sizeof(kBootRecovery) || fsync(misc)) {
        klog("system is write-protected, command not written, no restart");
    } else {
        klog("system is write-protected, restarting the recovery");
        /* Not "reboot,recovery": that also leaves the recovery mode in the PMIC. */
        if (__system_property_set("sys.powerctl", "reboot")) klog("restart failed, an update will fail");
    }
    if (misc >= 0) close(misc);
    return 0;
}
