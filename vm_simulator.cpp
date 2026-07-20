#include <stdio.h>
#include <assert.h>
#include <string.h>
#include <stdlib.h>
 
// ---- Configuration (CLI-settable) ----
const int MAX_FRAMES = 256;
int FRAMES = 128;                       // --frames=N
const char *trace_file = "addresses.txt"; // --trace=FILE

enum Policy { POLICY_FIFO, POLICY_LRU };
Policy policy = POLICY_FIFO;            // --policy=fifo|lru

// ---- Constants ----
const int page_shift = 8;
const int page_size = 1 << page_shift;
const int pages = 256;
const int TLBSIZE = 16;
 
// ---- Stats ----
int tlb_hits = 0;
int page_faults = 0;
int total_translations = 0;
 
// ---- State ----
int currtlbind = 0;
int next_free_frame = 0;
int frame_to_page[MAX_FRAMES];
unsigned long frame_last_used[MAX_FRAMES];
signed char physmem[MAX_FRAMES * (1 << page_shift)];
FILE *backing_store = NULL;
 
typedef struct {
    int valid;
    int page_number;
    int frame_number;
    unsigned long last_access_time;
} tlb_entry;
 
typedef struct {
    int valid;
    int frame_number;
} pt_entry;
 
tlb_entry tlb[TLBSIZE];
pt_entry pagetable[pages];
 
int pick_tlb_slot() {
    if (policy == POLICY_FIFO) {
        int v = currtlbind;
        currtlbind = (currtlbind + 1) % TLBSIZE;
        return v;
    }
    else {
        int victim = -1;
        for (int i=0; i < TLBSIZE; i++) {
            if (!tlb[i].valid){
                victim = i;
                break;
            }
        }
        if (victim == -1){
            victim = 0;
            for (int i=1; i<TLBSIZE; i++){
                if (tlb[i].last_access_time < tlb[victim].last_access_time){
                    victim = i;
                }
            }
        }
        return victim;
    }
}
 
// TODO(you): pick_frame() — FIFO branch = the next_free_frame logic below,
// LRU branch = min-scan over frame_last_used[]. Plus the 3 stamp sites.


int pick_frame() {
    if (policy == POLICY_FIFO) {
        int v = next_free_frame;
        next_free_frame = (next_free_frame + 1) % FRAMES;
        return v;
    }
    else {
        int victim = -1;
        for (int i=0; i < FRAMES; i++) {
            if (frame_to_page[i] == -1){
                victim = i;
                break;
            }
        }
        if (victim == -1){
            victim = 0;
            for (int i=1; i<FRAMES; i++){
                if (frame_last_used[i] < frame_last_used[victim]){
                    victim = i;
                }
            }
        }
        return victim;
    }
}

 
int translate (int logical_address){
    total_translations++;
    unsigned int page_number = logical_address >> page_shift;
    unsigned int offset = logical_address & (page_size-1);
    int frame_number = -1;
 
    for (int i=0; i < TLBSIZE; i++){
        if (tlb[i].valid && tlb[i].page_number == page_number){
            tlb_hits++;
            tlb[i].last_access_time = total_translations;
            frame_last_used[tlb[i].frame_number] = total_translations;
            printf("TLB Hit for page %d. Returning frame %d.\n", page_number, tlb[i].frame_number);
            return (tlb[i].frame_number << page_shift | offset);
        }
    }
 
    printf("TLB Miss for page %d. Checking page table...\n", page_number);
    if (pagetable[page_number].valid) {
        frame_last_used[pagetable[page_number].frame_number] = total_translations;
        frame_number = pagetable[page_number].frame_number;
    }
 
    if (frame_number == -1) {
        page_faults++;
        fseek(backing_store, page_number*page_size, SEEK_SET);
        int f = pick_frame();
        int replacee = frame_to_page[f];
        if (replacee != -1) {
            pagetable[replacee].valid = 0;
            for (int i=0; i<TLBSIZE; i++){
                if (tlb[i].valid && tlb[i].page_number == replacee){
                    tlb[i].valid = 0;
                    break;
                }
            }
        }
        frame_to_page[f] = page_number;
        fread(&physmem[f*page_size], 1, page_size, backing_store);
        pagetable[page_number].valid = 1;
        pagetable[page_number].frame_number = f;
        frame_number = f;
        frame_last_used[f] = total_translations;
    }
 
    int victim = pick_tlb_slot();
    tlb[victim].valid = 1;
    tlb[victim].page_number = page_number;
    tlb[victim].frame_number = frame_number;
    tlb[victim].last_access_time = total_translations;
 
    return (frame_number << page_shift | offset);
}
 
int main(int argc, char *argv[]) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--policy=fifo") == 0)      policy = POLICY_FIFO;
        else if (strcmp(argv[i], "--policy=lru") == 0)  policy = POLICY_LRU;
        else if (strncmp(argv[i], "--frames=", 9) == 0) FRAMES = atoi(argv[i] + 9);
        else if (strncmp(argv[i], "--trace=", 8) == 0)  trace_file = argv[i] + 8;
        else {
            fprintf(stderr, "Unknown arg: %s\nUsage: %s [--policy=fifo|lru] [--frames=N] [--trace=FILE]\n",
                    argv[i], argv[0]);
            return 1;
        }
    }
    if (FRAMES < 1 || FRAMES > MAX_FRAMES) {
        fprintf(stderr, "--frames must be 1..%d\n", MAX_FRAMES);
        return 1;
    }
 
    for (int i = 0; i < pages; i++) {
        pagetable[i].valid = 0;
    }
    for (int i = 0; i < TLBSIZE; i++) {
        tlb[i].valid = 0;
    }
    for (int i = 0; i < FRAMES; i++) {
        frame_to_page[i] = -1;
    }
 
    backing_store = fopen("BACKING_STORE.bin", "rb");
    if (backing_store == NULL) {
        fprintf(stderr, "Couldn't open backing store\n");
        return 1;
    }
 
    FILE *addr_file = fopen(trace_file, "r");
    if (addr_file == NULL) {
        fprintf(stderr, "Couldn't open trace file: %s\n", trace_file);
        return 1;
    }
 
    int logical;
    while (fscanf(addr_file, "%d", &logical) == 1){
        int phys = translate(logical);
        assert(physmem[phys] == (signed char)(logical % 251));
        printf("logical %d -> physical %d, value %d\n", logical, phys, physmem[phys]);
    }
 
    fclose(addr_file);
    fclose(backing_store);
 
    printf("policy=%s frames=%d trace=%s\n",
           policy == POLICY_FIFO ? "fifo" : "lru", FRAMES, trace_file);
    printf("TLB hit rate: %.2f%%\n", 100.0 * tlb_hits / total_translations);
    printf("Page fault rate: %.2f%%\n", 100.0 * page_faults / total_translations);
 
    return 0;
}