//              ---- disk.h ----
// this source code (making up part of the virtio-blk driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

#ifndef virtio_blk_disk_h
#define virtio_blk_disk_h

#include "virtio/virtio.h"

#define SECTOR 512 // (it's always this, whatever the real disk's is)

struct disk {
	struct disk *next;
	virtio v; // (our id for the disk is devmgr's: v.id)
	bool ready;
	u64 sectors;
	virtio_queue queue;
	struct shared *shared; // the memory that the device can use too
	u32 physical; // where it finds that
};

bool disk_init(struct disk *d); // (once v is ready)
bool disk_read(struct disk *d, u64 sector, u32 count, void *to); // (up to VFS_DISK_READ_MAX)

#endif
