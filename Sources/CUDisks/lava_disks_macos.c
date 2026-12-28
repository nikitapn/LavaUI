// The volumes macOS has mounted, behind the interface UDisks has on Linux.
// macOS mounts what is plugged in by itself, so there is nothing to mount by
// hand: a volume that is unmounted leaves the list.
#if defined(__APPLE__)

#include "lava_udisks.h"
#include <DiskArbitration/DiskArbitration.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>

static void copy_string(CFDictionaryRef about, CFStringRef key, char *out, size_t size) {
  CFTypeRef value = CFDictionaryGetValue(about, key);
  if (value == NULL || CFGetTypeID(value) != CFStringGetTypeID() ||
      !CFStringGetCString(value, out, (CFIndex)size, kCFStringEncodingUTF8)) {
    out[0] = '\0';
  }
}

int lava_disks_list(LavaDiskVolumeFn callback, void *user, char *error, size_t error_size) {
  struct statfs *mounts = NULL;
  // The variant that allocates: the list may be asked for on any thread.
  const int count = getmntinfo_r_np(&mounts, MNT_NOWAIT);
  if (count <= 0) {
    snprintf(error, error_size, "%s", strerror(errno));
    return -EIO;
  }
  DASessionRef session = DASessionCreate(NULL);
  for (int i = 0; i < count; ++i) {
    const struct statfs *fs = &mounts[i];
    // The system's own helpers (Preboot, VM…) are marked not to be browsed.
    if ((fs->f_flags & MNT_DONTBROWSE) || !(fs->f_flags & MNT_LOCAL) ||
        strncmp(fs->f_mntfromname, "/dev/", 5) != 0) {
      continue;
    }
    char label[256] = "", model[256] = "";
    int external = 0;
    DADiskRef disk = session ? DADiskCreateFromBSDName(NULL, session, fs->f_mntfromname) : NULL;
    CFDictionaryRef about = disk ? DADiskCopyDescription(disk) : NULL;
    if (about) {
      copy_string(about, kDADiskDescriptionVolumeNameKey, label, sizeof label);
      copy_string(about, kDADiskDescriptionDeviceModelKey, model, sizeof model);
      CFBooleanRef internal = CFDictionaryGetValue(about, kDADiskDescriptionDeviceInternalKey);
      // Absent for a disk image, which is as removable as anything.
      external = internal == NULL || !CFBooleanGetValue(internal);
      CFRelease(about);
    }
    if (disk) CFRelease(disk);
    const char *mount = fs->f_mntonname;
    const LavaDiskVolume volume = {
        .object_path = fs->f_mntfromname,
        .device = fs->f_mntfromname,
        .label = label,
        .hint_name = "",
        .filesystem = fs->f_fstypename,
        .partition_type = "",
        .model = model,
        .mount_points = &mount,
        .mount_count = 1,
        .size = (uint64_t)fs->f_blocks * fs->f_bsize,
        .external = external,
        .ignored = 0,
    };
    callback(user, &volume);
  }
  if (session) CFRelease(session);
  free(mounts);
  return 0;
}

typedef struct {
  dispatch_semaphore_t done;
  char *error;
  size_t error_size;
  int status;
} Unmount;

static void unmounted(DADiskRef disk, DADissenterRef dissenter, void *context) {
  (void)disk;
  Unmount *call = context;
  if (dissenter) {
    call->status = -EBUSY;
    CFStringRef why = DADissenterGetStatusString(dissenter);
    if (why == NULL || !CFStringGetCString(why, call->error, (CFIndex)call->error_size,
                                           kCFStringEncodingUTF8)) {
      snprintf(call->error, call->error_size, "The volume is in use.");
    }
  }
  dispatch_semaphore_signal(call->done);
}

int lava_disks_mount(const char *object_path, int unmount, char *result, size_t result_size,
                     char *error, size_t error_size) {
  if (result_size) result[0] = '\0';
  if (!unmount) {
    snprintf(error, error_size, "macOS mounts volumes itself.");
    return -ENOTSUP;
  }
  DASessionRef session = DASessionCreate(NULL);
  DADiskRef disk = session ? DADiskCreateFromBSDName(NULL, session, object_path) : NULL;
  if (disk == NULL) {
    if (session) CFRelease(session);
    snprintf(error, error_size, "No such volume.");
    return -ENOENT;
  }
  Unmount call = {dispatch_semaphore_create(0), error, error_size, 0};
  dispatch_queue_t queue = dispatch_queue_create("lava.disks", NULL);
  DASessionSetDispatchQueue(session, queue);
  // Always answered, by a dissenter if by nothing else, so `call` can live
  // here.
  DADiskUnmount(disk, kDADiskUnmountOptionDefault, unmounted, &call);
  dispatch_semaphore_wait(call.done, DISPATCH_TIME_FOREVER);
  DASessionSetDispatchQueue(session, NULL);
  dispatch_release(queue);
  dispatch_release(call.done);
  CFRelease(disk);
  CFRelease(session);
  return call.status;
}

#endif
