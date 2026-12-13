// hm-host-clear: the Mac's GPU draws into a QEMU guest's memory, the first step of the host Metal passthrough.
//
// The guest's RAM is a file shared with this process (build/mac/run-mac.sh HOSTRAM=FILE: QEMU's
// memory-backend-file with share=on; guest physical P is at file offset P - 0x40000000). Mapped here and wrapped
// whole as one Metal buffer (newBufferWithBytesNoCopy), any guest memory is the GPU's: a linear texture made on that
// buffer at a guest address is a guest image the GPU renders into, and the guest sees the pixels at once.
//
// This tool clears a rectangle of one such image -- by default the guest's panel (ramfb, 800x600 BGRA at the address
// the kernel prints: "MiniIOMobileFramebuffer: ... at physical 0xfc7a0000") -- with a render pass's clear colour, so
// that what is on the guest's screen was drawn by the GPU.
//
// usage: hm-host-clear RAMFILE [ADDR WIDTH HEIGHT ROWBYTES] R G B   (colour components 0..1)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint64_t kRamBase = 0x40000000ull;   // QEMU virt: where the guest's RAM starts

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc != 5 && argc != 9) {
			fprintf(stderr, "usage: %s RAMFILE [ADDR WIDTH HEIGHT ROWBYTES] R G B\n", argv[0]);
			return 2;
		}
		uint64_t addr = 0xfc7a0000ull, width = 800, height = 600, rowBytes = 3200;
		int c = 2;
		if (argc == 9) {
			addr = strtoull(argv[2], NULL, 0);
			width = strtoull(argv[3], NULL, 0);
			height = strtoull(argv[4], NULL, 0);
			rowBytes = strtoull(argv[5], NULL, 0);
			c = 6;
		}
		const double r = atof(argv[c]), g = atof(argv[c + 1]), b = atof(argv[c + 2]);

		int fd = open(argv[1], O_RDWR);
		struct stat st;
		if (fd < 0 || fstat(fd, &st) != 0) {
			perror(argv[1]);
			return 1;
		}
		void *ram = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (ram == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		if (addr < kRamBase || addr - kRamBase + height * rowBytes > (uint64_t)st.st_size) {
			fprintf(stderr, "%#llx: not inside the guest's RAM\n", (unsigned long long)addr);
			return 1;
		}

		id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
		id<MTLBuffer> guest = [dev newBufferWithBytesNoCopy:ram length:(NSUInteger)st.st_size
							    options:MTLResourceStorageModeShared deallocator:nil];
		if (guest == nil) {
			fprintf(stderr, "the GPU refused the guest's RAM as a buffer (%lld bytes; its limit %lu)\n",
				(long long)st.st_size, (unsigned long)[dev maxBufferLength]);
			return 1;
		}
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
											     width:width height:height mipmapped:NO];
		td.storageMode = MTLStorageModeShared;
		td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
		id<MTLTexture> image = [guest newTextureWithDescriptor:td offset:(NSUInteger)(addr - kRamBase) bytesPerRow:rowBytes];
		if (image == nil) {
			fprintf(stderr, "no texture at %#llx (%llux%llu, %llu bytes a row)\n", (unsigned long long)addr,
				(unsigned long long)width, (unsigned long long)height, (unsigned long long)rowBytes);
			return 1;
		}

		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		pass.colorAttachments[0].texture = image;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		pass.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, 1.0);
		id<MTLCommandQueue> queue = [dev newCommandQueue];
		id<MTLCommandBuffer> cb = [queue commandBuffer];
		[[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		if ([cb error] != nil) {
			fprintf(stderr, "the GPU failed: %s\n", [[[cb error] description] UTF8String]);
			return 1;
		}
		const uint8_t *px = (const uint8_t *)ram + (addr - kRamBase);
		const uint8_t *viaBuffer = (const uint8_t *)[guest contents] + (addr - kRamBase);
		printf("read back: through the mapping %u %u %u %u, through the buffer %u %u %u %u (buffer at %p, mapping at %p)\n",
		       px[0], px[1], px[2], px[3], viaBuffer[0], viaBuffer[1], viaBuffer[2], viaBuffer[3], [guest contents], ram);
		printf("%s cleared %llux%llu at guest %#llx to (%.2f %.2f %.2f) in %.3f ms of GPU time\n", [[dev name] UTF8String],
		       (unsigned long long)width, (unsigned long long)height, (unsigned long long)addr, r, g, b,
		       ([cb GPUEndTime] - [cb GPUStartTime]) * 1000);
		return 0;
	}
}
