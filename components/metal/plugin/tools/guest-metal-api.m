// A visionOS program for the HakiOS guest that uses Metal only through its public API: the device comes from
// MTLCreateSystemDefaultDevice(), which loads /System/Library/Extensions/HakiosMetal.bundle because the kernel's
// accelerator service names it (boot-arg metal=1; metal_all=1 shows it to a process other than the window server).
// A blit copies and fills shared buffers on the GPU, and the CPU checks every byte.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>

// What Metal's discovery depends on, said before asking it: the accelerator's two properties, and the bundle as NSBundle loads it
static void sayDiscovery(void) {
    const char* names[] = {"IOAcceleratorES", "IOAccelerator"};
    for (unsigned i = 0; i < 2; i++) {
        const char* name = names[i];
        io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name));
        CFTypeRef plugin = s ? IORegistryEntryCreateCFProperty(s, CFSTR("MetalPluginName"), kCFAllocatorDefault, 0) : NULL;
        CFTypeRef cls = s ? IORegistryEntryCreateCFProperty(s, CFSTR("MetalPluginClassName"), kCFAllocatorDefault, 0) : NULL;
        io_name_t entry = "";
        if (s) IORegistryEntryGetName(s, entry);
        printf("metal-api service %s: %s, name \"%s\", MetalPluginName %s, MetalPluginClassName %s\n", name, s ? "found" : "none",
               entry, plugin ? [[(__bridge id)plugin description] UTF8String] : "-", cls ? [[(__bridge id)cls description] UTF8String] : "-");
    }
    NSBundle* bundle = [NSBundle bundleWithPath:@"/System/Library/Extensions/HakiosMetal.bundle"];
    NSError* error = nil;
    BOOL loaded = [bundle loadAndReturnError:&error];
    printf("metal-api bundle %s, loaded %d, principal class %s, error %s\n", bundle ? "found" : "missing", loaded,
           bundle.principalClass ? class_getName(bundle.principalClass) : "-", error ? error.description.UTF8String : "-");
    NSArray* all = MTLCopyAllDevices();
    printf("metal-api MTLCopyAllDevices: %lu\n", (unsigned long)all.count);
}

int main(void) {
    @autoreleasepool {
        sayDiscovery();
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device == nil) {
            fprintf(stderr, "Metal guest: MTLCreateSystemDefaultDevice returned nil\n");
            return 1;
        }
        printf("metal-api device \"%s\" (%s)\n", device.name.UTF8String, object_getClassName(device));
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const NSUInteger size = 1 << 20, filled = 4096;
        id<MTLBuffer> from = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
        id<MTLBuffer> to = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
        if (queue == nil || from == nil || to == nil) {
            fprintf(stderr, "Metal guest: queue %p, buffers %p %p\n", (void*)queue, (void*)from, (void*)to);
            return 1;
        }
        uint32_t* words = from.contents;
        for (NSUInteger i = 0; i < size / 4; i++) words[i] = (uint32_t)(i * 2654435761u);
        memset(to.contents, 0, size);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:0 size:size];
        [blit fillBuffer:to range:NSMakeRange(size - filled, filled) value:0x5a];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "Metal guest: command buffer status %ld: %s\n", (long)cb.status,
                    cb.error.localizedDescription.UTF8String ?: "(no error)");
            return 1;
        }
        const uint32_t* got = to.contents;
        for (NSUInteger i = 0; i < (size - filled) / 4; i++) {
            if (got[i] != words[i]) {
                fprintf(stderr, "Metal guest: word %lu got %#x expected %#x\n", (unsigned long)i, got[i], words[i]);
                return 1;
            }
        }
        for (NSUInteger i = size - filled; i < size; i++) {
            if (((const uint8_t*)got)[i] != 0x5a) {
                fprintf(stderr, "Metal guest: filled byte %lu is %#x\n", (unsigned long)i, ((const uint8_t*)got)[i]);
                return 1;
            }
        }
        printf("metal-api blit ok: %lu bytes copied and %lu filled through MTLBlitCommandEncoder, every byte checked\n",
               (unsigned long)(size - filled), (unsigned long)filled);
    }
    return 0;
}
