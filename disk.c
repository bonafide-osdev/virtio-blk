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

#define REQUEST_READ 0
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
	if(virtio_reset(&d->v, 0) == 0 || d->v.config_length < sizeof(u64)){
		return false;
	}
	d->shared = dma_alloc((sizeof(struct shared) + 4095) & ~(size_t)4095, &d->physical);
	if(d->shared == NULL || !virtio_queue_make(&d->v, &d->queue, 0, 8)){
		printf("VIRTIO-BLK: FAILURE getting memory for a disk\n");
		return false;
	}
	virtio_start(&d->v);
	const volatile u32 *sectors = (const volatile u32 *)d->v.config; // (it's the first thing there)
	d->sectors = sectors[0] | ((u64)sectors[1] << 32);
	printf("VIRTIO-BLK: disk %u has %u KiB\n", (unsigned)d->v.id, (unsigned)(d->sectors / 2));
	return true;
}

// (there's only ever one request)
bool disk_read(struct disk *d, u64 sector, u32 count, void *to){
	const u32 length = count * SECTOR;
	if(count == 0 || length > sizeof(d->shared->data)){
		return false;
	}
	d->shared->request.type = REQUEST_READ;
	d->shared->request.sector = sector;
	d->shared->status = 0xFF;
	const virtio_buffer buffers[] = {
		{ d->physical + offsetof(struct shared, request), sizeof(d->shared->request), false },
		{ d->physical + offsetof(struct shared, data), length, true },
		{ d->physical + offsetof(struct shared, status), sizeof(d->shared->status), true },
	};
	if(virtio_queue_add(&d->queue, buffers, 3) < 0){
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
		printf("VIRTIO-BLK: couldn't read sector %u of disk %u\n", (unsigned)sector, (unsigned)d->v.id);
		return false;
	}
	memcpy(to, d->shared->data, length);
	return true;
}
