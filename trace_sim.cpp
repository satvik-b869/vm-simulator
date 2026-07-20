// trace_sim: virtual-memory simulator for real memory traces (valgrind lackey format)
// 64-bit virtual addresses, 4096-byte pages, hash-map page table, no physical data.
// Policies: FIFO, LRU, OPT (Belady's optimal — possible only because a trace replay
// knows the future).
//
// Usage: ./trace_sim --trace=FILE [--policy=fifo|lru|opt] [--frames=N] [--data-only]

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <unordered_map>
#include <vector>

// ---- Configuration ----
static int FRAMES = 64;
static const char *trace_file = NULL;
static bool data_only = false;

enum Policy { POLICY_FIFO, POLICY_LRU, POLICY_OPT };
static Policy policy = POLICY_FIFO;

// ---- Constants ----
static const int page_shift = 12;
static const int TLBSIZE = 16;
static const uint64_t NO_PAGE = ~0ULL;   // sentinel: frame is free
static const uint64_t NEVER   = ~0ULL;   // sentinel: page never accessed again

// ---- Stats ----
static unsigned long long tlb_hits = 0;
static unsigned long long page_faults = 0;
static unsigned long long total_refs = 0;

// ---- State ----
static int currtlbind = 0;
static int next_free_frame = 0;
static std::vector<uint64_t> frame_to_page;
static std::vector<unsigned long long> frame_last_used;   // LRU: last use (past)
static std::vector<uint64_t> frame_next_use;              // OPT: next use (future)
static std::unordered_map<uint64_t, int> pagetable;

// ---- Trace, fully loaded (OPT needs the future) ----
static std::vector<uint64_t> page_seq;   // page number of each reference, in order
static std::vector<uint64_t> next_use;   // next_use[i] = index of next access to
                                         // page_seq[i] after i, or NEVER

struct tlb_entry {
    int valid = 0;
    uint64_t page_number = 0;
    int frame_number = -1;
    unsigned long long last_access_time = 0;
};
static tlb_entry tlb[TLBSIZE];


// ============================================================================
// TODO(Vik) #1: build next_use[] with one backward pass.
//
// Walk i from page_seq.size()-1 down to 0. Keep a hash map last_seen:
// page -> the smallest index > i where that page appears (i.e., the most
// recent index you've visited, since you're walking backwards).
//   next_use[i] = last_seen[page_seq[i]]  (NEVER if the page isn't in the map)
//   then set last_seen[page_seq[i]] = i
// ============================================================================
static void build_next_use() {
    next_use.assign(page_seq.size(), NEVER);
    std::unordered_map<uint64_t, size_t> last_seen;
    // TODO(Vik): backward pass goes here
    for (size_t i = page_seq.size(); i-- > 0; ) {
        if (last_seen.find(page_seq[i]) != last_seen.end()) {
            next_use[i] = last_seen[page_seq[i]];
        }
        last_seen[page_seq[i]] = i;
    }
}

static int pick_tlb_slot() {
    if (policy == POLICY_FIFO) {
        int v = currtlbind;
        currtlbind = (currtlbind + 1) % TLBSIZE;
        return v;
    }
    // LRU slot selection also serves OPT mode (TLB policy is held fixed at LRU
    // for OPT so the comparison isolates the *page replacement* policy).
    int victim = -1;
    for (int i = 0; i < TLBSIZE; i++) {
        if (!tlb[i].valid) { victim = i; break; }
    }
    if (victim == -1) {
        victim = 0;
        for (int i = 1; i < TLBSIZE; i++) {
            if (tlb[i].last_access_time < tlb[victim].last_access_time) victim = i;
        }
    }
    return victim;
}

// ============================================================================
// TODO(Vik) #2: the OPT branch of pick_frame.
//
// Same shape as the LRU branch: free frame first (frame_to_page[i] == NO_PAGE),
// otherwise scan all frames and evict the one whose frame_next_use is LARGEST
// (needed furthest in the future; NEVER, being max uint64, wins automatically).
// Contrast with LRU, which evicts the SMALLEST frame_last_used — same scan,
// opposite direction of time.
// ============================================================================
static int pick_frame() {
    if (policy == POLICY_FIFO) {
        int v = next_free_frame;
        next_free_frame = (next_free_frame + 1) % FRAMES;
        return v;
    }
    if (policy == POLICY_LRU) {
        int victim = -1;
        for (int i = 0; i < FRAMES; i++) {
            if (frame_to_page[i] == NO_PAGE) { victim = i; break; }
        }
        if (victim == -1) {
            victim = 0;
            for (int i = 1; i < FRAMES; i++) {
                if (frame_last_used[i] < frame_last_used[victim]) victim = i;
            }
        }
        return victim;
    }
    // POLICY_OPT
    int victim = 0;
    for (int i = 0; i < FRAMES; i++) {
        if (frame_to_page[i] == NO_PAGE) return i;
        if (frame_next_use[i] > frame_next_use[victim]) victim = i;
    }
    return victim;
}

// idx = position of this reference in page_seq (gives OPT its future via next_use[idx])
static void access(size_t idx) {
    total_refs++;
    uint64_t page_number = page_seq[idx];

    for (int i = 0; i < TLBSIZE; i++) {
        if (tlb[i].valid && tlb[i].page_number == page_number) {
            tlb_hits++;
            tlb[i].last_access_time = total_refs;
            frame_last_used[tlb[i].frame_number] = total_refs;
            frame_next_use[tlb[i].frame_number] = next_use[idx];
            return;
        }
    }

    int frame_number = -1;
    auto it = pagetable.find(page_number);
    if (it != pagetable.end()) {
        frame_number = it->second;
        frame_last_used[frame_number] = total_refs;
        frame_next_use[frame_number] = next_use[idx];
    }

    if (frame_number == -1) {
        page_faults++;
        int f = pick_frame();
        uint64_t replacee = frame_to_page[f];
        if (replacee != NO_PAGE) {
            pagetable.erase(replacee);
            for (int i = 0; i < TLBSIZE; i++) {
                if (tlb[i].valid && tlb[i].page_number == replacee) {
                    tlb[i].valid = 0;
                    break;
                }
            }
        }
        frame_to_page[f] = page_number;
        pagetable[page_number] = f;
        frame_last_used[f] = total_refs;
        frame_next_use[f] = next_use[idx];
        frame_number = f;
    }

    int victim = pick_tlb_slot();
    tlb[victim].valid = 1;
    tlb[victim].page_number = page_number;
    tlb[victim].frame_number = frame_number;
    tlb[victim].last_access_time = total_refs;
}

int main(int argc, char *argv[]) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--policy=fifo") == 0)      policy = POLICY_FIFO;
        else if (strcmp(argv[i], "--policy=lru") == 0)  policy = POLICY_LRU;
        else if (strcmp(argv[i], "--policy=opt") == 0)  policy = POLICY_OPT;
        else if (strncmp(argv[i], "--frames=", 9) == 0) FRAMES = atoi(argv[i] + 9);
        else if (strncmp(argv[i], "--trace=", 8) == 0)  trace_file = argv[i] + 8;
        else if (strcmp(argv[i], "--data-only") == 0)   data_only = true;
        else {
            fprintf(stderr, "Unknown arg: %s\nUsage: %s --trace=FILE [--policy=fifo|lru|opt] [--frames=N] [--data-only]\n",
                    argv[i], argv[0]);
            return 1;
        }
    }
    if (!trace_file) { fprintf(stderr, "--trace=FILE is required\n"); return 1; }
    if (FRAMES < 1)  { fprintf(stderr, "--frames must be >= 1\n");    return 1; }

    frame_to_page.assign(FRAMES, NO_PAGE);
    frame_last_used.assign(FRAMES, 0);
    frame_next_use.assign(FRAMES, NEVER);

    // Load the whole trace as a page-number sequence
    FILE *fp = fopen(trace_file, "r");
    if (!fp) { fprintf(stderr, "Couldn't open trace file: %s\n", trace_file); return 1; }
    char line[256];
    while (fgets(line, sizeof line, fp)) {
        const char *p;
        if (line[0] == 'I') {
            if (data_only) continue;
            p = line + 1;
        } else if (line[0] == ' ' &&
                   (line[1] == 'L' || line[1] == 'S' || line[1] == 'M')) {
            p = line + 2;
        } else {
            continue;
        }
        page_seq.push_back(strtoull(p, NULL, 16) >> page_shift);
    }
    fclose(fp);

    if (page_seq.empty()) {
        fprintf(stderr, "No memory references parsed from %s — is it a lackey trace?\n", trace_file);
        return 1;
    }

    if (policy == POLICY_OPT) build_next_use();
    else next_use.assign(page_seq.size(), NEVER);  // harmless placeholder for fifo/lru

    for (size_t i = 0; i < page_seq.size(); i++) access(i);

    printf("policy=%s frames=%d trace=%s%s\n",
           policy == POLICY_FIFO ? "fifo" : policy == POLICY_LRU ? "lru" : "opt",
           FRAMES, trace_file, data_only ? " (data refs only)" : "");
    printf("references:      %llu\n", total_refs);
    printf("TLB hit rate:    %.4f%%  (%llu hits)\n", 100.0 * tlb_hits / total_refs, tlb_hits);
    printf("page fault rate: %.4f%%  (%llu faults)\n", 100.0 * page_faults / total_refs, page_faults);
    return 0;
}
