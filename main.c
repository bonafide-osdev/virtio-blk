//              ---- main.c ----
// this source code (making up part of the virtio-blk driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// Disks that a virtual machine has (qemu's -drive if=virtio)

#include <pthread.h>
#include "stdio.h"
#include "stdlib.h"
#include "sys/os.h"
#include "extra/threads.h"
#include "devmgr/devmgr.h"
#include "vfs/disk.h"

#include "disk.h"

// Any of the packets that devmgr, VFS or an FS driver sends
union packet {
	devmgr_packet header; // (VFS's is the same)
	devmgr_driver_find_device device;
	devmgr_device_get_info info;
	devmgr_driver_engine_connect engine;
	vfs_disk_read read;
	vfs_disk_write write;
	vfs_disk_sync sync;
	char data[sizeof(vfs_disk_write) + VFS_DISK_READ_MAX];
	vfs_disk_fs_driver fs;
};

static struct disk *disks = NULL;
static cap_id vfs = { 0 }; // (once it has us)

static pthread_mutex_t lock; // (for everything but getting messages)
static bool flushing = false; // is there a thread that does ? (If not, it's done for each write)

#define THREAD_STACK 0x4000
#define FLUSH_TIME 1000 // (in ms)

static void flush_all(void){
	for(struct disk *d = disks; d != NULL; d = d->next){
		disk_flush(d);
	}
}

// Flushing takes a while, so it isn't done for each write
static void flusher(void *param){
	(void)param;
	while(thread_sleep(FLUSH_TIME)){
		pthread_mutex_lock(&lock);
		flush_all();
		pthread_mutex_unlock(&lock);
	}
	printf("VIRTIO-BLK: can't wait, so each write is flushed\n");
	pthread_mutex_lock(&lock);
	flushing = false;
	flush_all();
	pthread_mutex_unlock(&lock);
}

static struct disk *find(u32 id){
	struct disk *d = disks;
	while(d != NULL && d->v.id != id){
		d = d->next;
	}
	return d;
}

static void tell_vfs(const struct disk *d){
	const vfs_disk_register vdr = {
		.header = { VFS_DISK_REGISTER, sizeof(vdr) - sizeof(vfs_packet) },
		.localid = d->v.id,
		.block_size = SECTOR,
		.blocks = d->sectors,
		.readable = true,
		.writable = d->writable,
	};
	if(!ipc_reply(vfs, (void *)&vdr, sizeof(vdr), NULL, 0)){
		printf("VIRTIO-BLK: couldn't talk to VFS\n");
	}
}

static void engine_connected(cap_id cap){
	vfs = cap;
	for(const struct disk *d = disks; d != NULL; d = d->next){
		if(d->ready){
			tell_vfs(d);
		}
	}
}

// devmgr has found us a device
static void device_found(u32 id){
	struct disk *d = calloc(1, sizeof(struct disk));
	if(d == NULL){
		printf("VIRTIO-BLK: no memory\n");
		return;
	}
	d->next = disks;
	disks = d;
	virtio_find(&d->v, id);
}

static void got_info(const devmgr_device_get_info *ddgi){
	struct disk *d = find(ddgi->Did);
	if(d != NULL && virtio_got_info(&d->v, ddgi) == virtio_ready && disk_init(d)){
		d->ready = true;
		if(d->writable && !flushing){
			flushing = (create_thread(flusher, NULL, THREAD_STACK).id != 0);
		}
		if(vfs.id != 0){
			tell_vfs(d);
		}
	}
}

// Does a disk have all of these ?
static bool has_blocks(const struct disk *d, u64 block, u32 count){
	return d != NULL && d->ready && block < d->sectors && count <= d->sectors - block;
}

static void read_blocks(cap_id from, const vfs_disk_read *vdr){
	static union {
		vfs_disk_read_reply reply;
		char data[sizeof(vfs_disk_read_reply) + VFS_DISK_READ_MAX];
	} r;
	struct disk *d = find(vdr->localid);
	u32 count = vdr->count;
	if(!has_blocks(d, vdr->block, count) || !disk_read(d, vdr->block, count, r.reply.data)){
		count = 0;
	}
	const size_t size = sizeof(r.reply) + count * SECTOR;
	r.reply.header = (vfs_packet){ VFS_DISK_READ, size - sizeof(vfs_packet) };
	r.reply.localid = vdr->localid;
	r.reply.uid = vdr->uid;
	r.reply.count = count;
	if(!ipc_reply(from, &r, size, NULL, 0)){
		printf("VIRTIO-BLK: couldn't answer a read\n");
	}
}

// Say how much of something that isn't a read has been done
static void answer(cap_id from, u32 type, u32 localid, u32 uid, u32 count){
	const vfs_disk_read_reply reply = {
		.header = { type, sizeof(reply) - sizeof(vfs_packet) },
		.localid = localid,
		.uid = uid,
		.count = count,
	};
	if(!ipc_reply(from, (void *)&reply, sizeof(reply), NULL, 0)){
		printf("VIRTIO-BLK: couldn't answer an FS driver\n");
	}
}

static void write_blocks(cap_id from, const vfs_disk_write *vdw){
	struct disk *d = find(vdw->localid);
	const bool ok = has_blocks(d, vdw->block, vdw->count) && disk_write(d, vdw->block, vdw->count, vdw->data);
	if(ok && !flushing){
		disk_flush(d);
	}
	answer(from, VFS_DISK_WRITE, vdw->localid, vdw->uid, ok ? vdw->count : 0);
}

static void sync_disk(cap_id from, const vfs_disk_sync *vds){
	struct disk *d = find(vds->localid);
	answer(from, VFS_DISK_SYNC, vds->localid, vds->uid, (d != NULL && d->ready && disk_sync(d)) ? 1 : 0);
}

// Is it a write, with all of its data ?
static bool is_write(const union packet *p, size_t size){
	return size >= sizeof(p->write) && p->header.type == VFS_DISK_WRITE && p->write.count <= VFS_DISK_READ_MAX / SECTOR
		&& size - sizeof(p->write) == (size_t)p->write.count * SECTOR;
}

static void handle_message(cap_id from, const union packet *p, size_t size){
	const bool devmgr = (from.id == devmgr_get_cap().id);
	if(devmgr && size == sizeof(p->device) && p->header.type == DEVMGR_DRIVER_FIND_DEVICE){
		device_found(p->device.Did);
	}else if(devmgr && size == sizeof(p->info) && p->header.type == DEVMGR_DEVICE_GET_INFO){
		got_info(&p->info);
	}else if(devmgr && size == sizeof(p->engine) && p->header.type == DEVMGR_DRIVER_ENGINE_CONNECT){
		engine_connected(p->engine.cap);
	}else if(!devmgr && size == sizeof(p->read) && p->header.type == VFS_DISK_READ){
		read_blocks(from, &p->read);
	}else if(!devmgr && is_write(p, size)){
		write_blocks(from, &p->write);
	}else if(!devmgr && size == sizeof(p->sync) && p->header.type == VFS_DISK_SYNC){
		sync_disk(from, &p->sync);
	}else if(!devmgr && size == sizeof(p->fs) && p->header.type == VFS_DISK_FS_DRIVER){
		printf("VIRTIO-BLK: an FS driver has disk %u\n", (unsigned)p->fs.localid);
	}else{
		printf("VIRTIO-BLK: not handling 0x%x atm\n", (unsigned)p->header.type);
	}
}

int main(void){
	if(pthread_mutex_init(&lock, NULL) != 0){
		printf("VIRTIO-BLK: FAILURE, there's no memory\n");
		return 1;
	}
	// (the first is for devices that have the old interface too)
	if(!devmgr_driv_init("VirtIO-blk", "DISK", "STORAGE")
			|| !devmgr_driv_find_devices(VIRTIO_VENDOR, 0x1001)
			|| !devmgr_driv_find_devices(VIRTIO_VENDOR, 0x1042)){
		printf("VIRTIO-BLK: FAILURE telling devmgr about us\n");
		return 1;
	}
	printf("VIRTIO-BLK: started\n");
	while(1){
		static union packet p;
		cap_id from = { CAP_ALL };
		const size_t size = ipc_recv(&from, &p, sizeof(p), NULL, 0, true);
		if(size == 0){
			yield(); // (NPM's doesn't wait)
			continue;
		}
		pthread_mutex_lock(&lock);
		handle_message(from, &p, size);
		pthread_mutex_unlock(&lock);
	}
}
