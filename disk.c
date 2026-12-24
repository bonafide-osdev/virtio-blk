//              ---- disk.c ----
// this source code (making up part of the virtio-blk driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

#include <stddef.h>
#include "stdio.h"
#include "string.h"
#include "sys/os.h"
#include "extra/dma.h"
#include "vfs/disk.h"

#include "disk.h"

#define FEATURE_READ_ONLY (1ULL << 5)

// With this, what's written isn't safe until there's a flush request. (It's a lot slower without it)
#define FEATURE_FLUSH (1ULL << 9)

#define REQUEST_READ 0
#define REQUEST_WRITE 1
#define REQUEST_FLUSH 4
#define STATUS_OK 0

struct shared {
	struct {
		u32 type;
		u32 reserved;
		u64 sector;
	} request;
	u8 status;
	u8 data[VFS_DISK_READ_MAX] __attribute__((aligned(512)));
};

bool disk_init(struct disk *d){
	const u64 features = virtio_reset(&d->v, FEATURE_READ_ONLY | FEATURE_FLUSH);
	if(features == 0 || d->v.config_length < sizeof(u64)){
		return false;
	}
	d->writable = !(features & FEATURE_READ_ONLY);
	d->has_cache = (features & FEATURE_FLUSH) != 0;
	d->shared = dma_alloc((sizeof(struct shared) + 4095) & ~(size_t)4095, &d->physical);
	if(d->shared == NULL || !virtio_queue_make(&d->v, &d->queue, 0, 8)){
		printf("VIRTIO-BLK: FAILURE getting memory for a disk\n");
		return false;
	}
	virtio_start(&d->v);
	const volatile u32 *sectors = (const volatile u32 *)d->v.config; // (it's the first thing there)
	d->sectors = sectors[0] | ((u64)sectors[1] << 32);
	printf("VIRTIO-BLK: disk %u has %u KiB%s\n", (unsigned)d->v.id, (unsigned)(d->sectors / 2),
		d->writable ? "" : ", and is read-only");
	return true;
}

// Read or write what's in the shared memory, or flush (length is 0). There's only ever one request
static bool request(struct disk *d, u32 type, u64 sector, u32 length){
	d->shared->request.type = type;
	d->shared->request.sector = sector;
	d->shared->status = 0xFF;
	virtio_buffer buffers[3];
	size_t count = 0;
	buffers[count++] = (virtio_buffer){ d->physical + offsetof(struct shared, request), sizeof(d->shared->request), false };
	if(length > 0){
		buffers[count++] = (virtio_buffer){ d->physical + offsetof(struct shared, data), length, type == REQUEST_READ };
	}
	buffers[count++] = (virtio_buffer){ d->physical + offsetof(struct shared, status), sizeof(d->shared->status), true };
	if(virtio_queue_add(&d->queue, buffers, count) < 0){
		return false;
	}
	virtio_queue_notify(&d->queue);
	// (another device can have the same interrupt. If this one's has been already, wait_irq knows)
	while(virtio_queue_take(&d->queue, NULL) < 0){
		if(!wait_irq(d->v.irq)){
			printf("VIRTIO-BLK: FAILURE, can't wait for IRQ %u\n", d->v.irq);
			return false;
		}
		virtio_interrupted(&d->v);
	}
	virtio_interrupted(&d->v); // (so that it isn't still asking for one)
	if(*(volatile u8 *)&d->shared->status != STATUS_OK){
		static const char *const names[] = { [REQUEST_READ] = "read", [REQUEST_WRITE] = "write", [REQUEST_FLUSH] = "flush" };
		printf("VIRTIO-BLK: couldn't %s disk %u (at sector %u)\n", names[type], (unsigned)d->v.id, (unsigned)sector);
		return false;
	}
	return true;
}

static bool is_length_ok(const struct disk *d, u32 count){
	return count > 0 && count <= sizeof(d->shared->data) / SECTOR;
}

bool disk_read(struct disk *d, u64 sector, u32 count, void *to){
	if(!is_length_ok(d, count) || !request(d, REQUEST_READ, sector, count * SECTOR)){
		return false;
	}
	memcpy(to, d->shared->data, count * SECTOR);
	return true;
}

bool disk_write(struct disk *d, u64 sector, u32 count, const void *from){
	if(!d->writable || !is_length_ok(d, count)){
		return false;
	}
	memcpy(d->shared->data, from, count * SECTOR);
	d->changed = d->has_cache;
	return request(d, REQUEST_WRITE, sector, count * SECTOR);
}

void disk_flush(struct disk *d){
	if(d->changed){
		d->changed = false;
		d->sync_failed = !request(d, REQUEST_FLUSH, 0, 0) || d->sync_failed;
	}
}

bool disk_sync(struct disk *d){
	disk_flush(d);
	const bool ok = !d->sync_failed;
	d->sync_failed = false;
	return ok;
}
