#include "executable_memory.h"

#if defined(__APPLE__)
#include <mach/mach.h>

uint64_t executable_bytes() {
    uint64_t total = 0;
    vm_address_t address = 0;
    for (;;) {
        vm_size_t size = 0;
        natural_t depth = 64;
        vm_region_submap_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &address, &size, &depth, reinterpret_cast<vm_region_recurse_info_t>(&info), &count)) return total;
        if (info.protection & VM_PROT_EXECUTE) total += size;
        address += size;
    }
}
#else
#include <cinttypes>
#include <cstdio>

uint64_t executable_bytes() {
    uint64_t total = 0, from, to;
    char rights[5], line[512];
    FILE* maps = fopen("/proc/self/maps", "r");
    while (fgets(line, sizeof line, maps))
        if (sscanf(line, "%" SCNx64 "-%" SCNx64 " %4s", &from, &to, rights) == 3 && rights[2] == 'x') total += to - from;
    fclose(maps);
    return total;
}
#endif
