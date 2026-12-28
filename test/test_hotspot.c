/* test_hotspot.c -- unit test for the hot-spot profiler (src/core/hotspot.c).
 *
 * Drives the hooks directly with known PCs and checks: nothing is counted
 * while off or during skipped frames; local-RAM and outside-RAM PCs land in
 * the right slots with their stall ticks; the 68K PC is taken as 24 bits; a
 * full hash spills into "untracked" without losing the total; region names;
 * the JSON report (window numbering, top-N order with the lower address
 * first on a tie, shares); the log lines; a repeated request keeps the run;
 * shutdown reports the partial window as final.
 *
 * Also: odd RISC PCs are kept apart from the even word they sit in; a
 * branch's delay slot (hotspot_risc_slot) is counted at its own PC and its
 * stall ticks come off the branch's, nested slots included; on POSIX, the
 * report's temporary file never writes through a symlink planted under its
 * name, leaves no temporary file behind, and a report that cannot be put
 * in place leaves what was at the path alone; with glibc or on macOS, a
 * request whose tables could not be allocated can be retried.
 *
 * Built a second time with HOTSPOT_TEST_STDIO_FILES (test/test_hotspot_stdio)
 * to run hotspot.c's plain-stdio file fallback (consoles): there, putting
 * the report in place never deletes a file of the user's named
 * <report>.old.
 *
 * Links hotspot.c directly (like test_bus_profile).
 */
#if defined(__unix__) || defined(__APPLE__)
#define HS_TEST_POSIX 1
#if !defined(_POSIX_C_SOURCE) && !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L    /* symlink(), lstat() under -std=c99 */
#endif
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#endif
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "../src/core/hotspot.h"

static int fails = 0;
static int log_lines = 0;

#if defined(__GLIBC__) || defined(__APPLE__)
/* calloc() taken over so the test can make the profiler's table
 * allocation fail.  Built on malloc(), so libc's free() releases it. */
#define HS_TEST_CALLOC_FAIL 1
static int calloc_fails = 0;

void *calloc(size_t n, size_t size)
{
    void *p;

    if (calloc_fails || (size && n > (size_t)-1 / size))
        return NULL;
    p = malloc(n * size != 0 ? n * size : 1);
    if (p)
        memset(p, 0, n * size);
    return p;
}
#endif
static char last_log[1024];

static void check(int cond, const char *what)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) fails++;
}

static void count_log(const char *line)
{
    log_lines++;
    strncpy(last_log, line, sizeof(last_log) - 1);
    last_log[sizeof(last_log) - 1] = '\0';
    if (!strncmp(line, "[hotspot] GPU top:", 18))
        printf("  log: %s\n", line);
}

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    char *buf;
    long len;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (char *)malloc((size_t)len + 1);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len)
    {
        fclose(f);
        free(buf);
        return NULL;
    }
    buf[len] = '\0';
    fclose(f);
    return buf;
}

/* The JSON object of one processor ("gpu", ...), as a pointer into doc. */
static const char *proc_obj(const char *doc, const char *key)
{
    char pat[32];
    sprintf(pat, "\"%s\":{", key);
    return strstr(doc, pat);
}

static double num_after(const char *from, const char *key)
{
    char pat[64];
    const char *p;
    sprintf(pat, "\"%s\":", key);
    p = from ? strstr(from, pat) : NULL;
    return p ? strtod(p + strlen(pat), NULL) : -1.0;
}

static void end_frames(int n)
{
    int i;
    for (i = 0; i < n; i++)
        HOTSPOT_END_FRAME();
}

#if defined(HS_TEST_POSIX) && !defined(HOTSPOT_TEST_STDIO_FILES)
/* Regular files (not symlinks) in "." whose name starts with prefix. */
static int count_files(const char *prefix)
{
    DIR *d = opendir(".");
    struct dirent *e;
    struct stat st;
    int n = 0;

    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL)
        if (!strncmp(e->d_name, prefix, strlen(prefix))
            && lstat(e->d_name, &st) == 0 && S_ISREG(st.st_mode))
            n++;
    closedir(d);
    return n;
}
#endif

int main(void)
{
    const char *path = "test_hotspot.tmp.json";
    struct HotspotConfig hc;
    uint64_t stall;
    char *doc;
    const char *gpu, *m68k, *top, *p1, *p2;
    uint32_t pc;
    int i;

    remove(path);

    /* Off: the macros count nothing. */
    check(hotspotActive == 0 && hotspotEnabled == 0, "off by default");
    HOTSPOT_M68K_PC(0x802000);
    HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03000, 1);
    check(hotspot_count(HOTSPOT_M68K, 0x802000, NULL) == 0
          && hotspot_count(HOTSPOT_GPU, 0xF03000, NULL) == 0,
          "nothing counted while off");

    /* Regions. */
    check(!strcmp(hotspot_region_name(0x000400), "DRAM"), "region DRAM");
    check(!strcmp(hotspot_region_name(0x3FF000), "DRAM"), "region DRAM mirror");
    check(!strcmp(hotspot_region_name(0x802000), "cart"), "region cart");
    check(!strcmp(hotspot_region_name(0xE00100), "boot ROM"), "region boot ROM");
    check(!strcmp(hotspot_region_name(0xF03FFE), "GPU RAM"), "region GPU RAM");
    check(!strcmp(hotspot_region_name(0xF1B000), "DSP RAM"), "region DSP RAM");
    check(!strcmp(hotspot_region_name(0xF1CFFE), "DSP RAM"), "region DSP RAM end");
    check(!strcmp(hotspot_region_name(0xF00050), "I/O"), "region I/O");
    check(!strcmp(hotspot_region_name(0xFF0000), "other"), "region other");

    /* Window of 3 frames after 2 skipped ones, JSON and log, top 4. */
    memset(&hc, 0, sizeof(hc));
    hc.out_mask  = HOTSPOT_OUT_JSON | HOTSPOT_OUT_LOG;
    hc.json_path = path;
    hc.frames    = 3;
    hc.skip      = 2;
    hc.top_n     = 4;
    check(hotspot_configure(&hc, count_log) == 1, "configure");
    check(hotspotEnabled == 1 && hotspotActive == 0, "skipping first frames");

    HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03000, 9);
    end_frames(1);
    check(hotspotActive == 0, "still skipping after frame 1");
    HOTSPOT_M68K_PC(0x802000);
    end_frames(1);
    check(hotspotActive == 1, "counting from frame 3");
    check(hotspot_count(HOTSPOT_GPU, 0xF03000, NULL) == 0
          && hotspot_count(HOTSPOT_M68K, 0x802000, NULL) == 0,
          "skipped frames not counted");

    /* GPU: local RAM and outside it.  F03010 and F03020 tie on count. */
    for (i = 0; i < 10; i++)
        HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03020, 0);
    for (i = 0; i < 10; i++)
        HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03010, 3);
    for (i = 0; i < 5; i++)
        HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03000, 0);
    for (i = 0; i < 7; i++)
        HOTSPOT_RISC_PC(HOTSPOT_GPU, 0x004000, 50);
    HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03FFE, 0);
    HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03004, 0);
    /* DSP: both ends of local RAM. */
    HOTSPOT_RISC_PC(HOTSPOT_DSP, 0xF1B000, 0);
    HOTSPOT_RISC_PC(HOTSPOT_DSP, 0xF1B000, 0);
    HOTSPOT_RISC_PC(HOTSPOT_DSP, 0xF1CFFE, 2);
    /* 68K: the top byte is not part of the address. */
    for (i = 0; i < 4; i++)
        HOTSPOT_M68K_PC(0x802000);
    HOTSPOT_M68K_PC(0xFF802000u);

    check(hotspot_count(HOTSPOT_GPU, 0xF03010, &stall) == 10 && stall == 30,
          "GPU local count + stall");
    check(hotspot_count(HOTSPOT_GPU, 0x004000, &stall) == 7 && stall == 350,
          "GPU outside-RAM count + stall (hash)");
    check(hotspot_count(HOTSPOT_GPU, 0xF03FFE, NULL) == 1,
          "GPU last word of local RAM");
    check(hotspot_count(HOTSPOT_DSP, 0xF1B000, NULL) == 2
          && hotspot_count(HOTSPOT_DSP, 0xF1CFFE, &stall) == 1 && stall == 2,
          "DSP local RAM both ends");
    check(hotspot_count(HOTSPOT_M68K, 0x802000, NULL) == 5,
          "68K PC taken as 24 bits");

    end_frames(2);
    doc = slurp(path);
    check(doc == NULL, "no report before the window is full");
    free(doc);
    end_frames(1);                         /* frame 5: window 3..5 closes */
    doc = slurp(path);
    check(doc != NULL, "report written at the end of the window");
    if (doc)
    {
        check(strstr(doc, "\"window\":{\"index\":1,\"first_frame\":3,"
                          "\"last_frame\":5,\"frames\":3,\"final\":false}")
              != NULL, "window numbering");
        gpu = proc_obj(doc, "gpu");
        m68k = proc_obj(doc, "m68k");
        check(num_after(gpu, "instructions") == 34.0, "GPU instructions");
        check(num_after(gpu, "stall_ticks") == 380.0, "GPU stall ticks");
        check(num_after(gpu, "distinct_pcs") == 6.0, "GPU distinct PCs");
        check(num_after(gpu, "DRAM") == 7.0 && num_after(gpu, "GPU RAM") == 27.0,
              "GPU regions");
        top = gpu ? strstr(gpu, "\"top\":[") : NULL;
        p1 = top ? strstr(top, "0xF03010") : NULL;
        p2 = top ? strstr(top, "0xF03020") : NULL;
        check(p1 && p2 && p1 < p2, "tie broken by the lower address");
        check(top && strstr(top, "\"pc\":\"0xF03010\",\"addr\":15740944,"
                                 "\"region\":\"GPU RAM\",\"count\":10,"
                                 "\"pct\":29.412,\"stall_ticks\":30,"
                                 "\"stall_pct\":7.895}") != NULL,
              "entry fields and shares");
        p1 = top ? strstr(top, "0x004000") : NULL;
        p2 = top ? strstr(top, "\"top_stalls\"") : NULL;
        check(p1 && p2 && p1 < p2, "outside-RAM PC in GPU top 4");
        {
            int n = 0;
            const char *q = top;
            while (q && p2 && (q = strstr(q, "\"pc\":")) != NULL && q < p2)
            {
                n++;
                q++;
            }
            check(n == 4 && strstr(top, "0xF03000") < p2,
                  "top lists 4 entries");
        }
        check(p2 && strstr(p2, "\"top_stalls\":[{\"pc\":\"0x004000\"") == p2,
              "worst staller first in top_stalls");
        check(num_after(m68k, "instructions") == 5.0
              && strstr(m68k, "\"region\":\"cart\"") != NULL, "68K report");
        free(doc);
    }
    check(log_lines >= 3, "log lines written");
    check(hotspot_count(HOTSPOT_GPU, 0xF03010, NULL) == 0,
          "counts reset for the next window");

    /* Same request again: the run (frame numbering) carries on. */
    HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03100, 0);
    check(hotspot_configure(&hc, count_log) == 1
          && hotspot_count(HOTSPOT_GPU, 0xF03100, NULL) == 1,
          "same request keeps the run");

    /* Shutdown reports the partial window, marked final. */
    end_frames(1);
    hotspot_shutdown();
    check(hotspotActive == 0 && hotspotEnabled == 0, "off after shutdown");
    doc = slurp(path);
    check(doc && strstr(doc, "\"index\":2,\"first_frame\":6,\"last_frame\":6,"
                             "\"frames\":1,\"final\":true") != NULL,
          "partial window reported at shutdown");
    free(doc);
    HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03100, 0);
    check(hotspot_count(HOTSPOT_GPU, 0xF03100, NULL) == 0,
          "nothing counted after shutdown");

    /* A full 68K hash spills into "untracked"; the total stays exact. */
    remove(path);
    memset(&hc, 0, sizeof(hc));
    hc.out_mask  = HOTSPOT_OUT_JSON;
    hc.json_path = path;
    hc.frames    = 1;
    check(hotspot_configure(&hc, NULL) == 1 && hotspotActive,
          "configure without skip counts at once");
    for (pc = 0; pc < 40000u * 2u; pc += 2)
        HOTSPOT_M68K_PC(pc);
    end_frames(1);
    doc = slurp(path);
    m68k = doc ? proc_obj(doc, "m68k") : NULL;
    if (m68k)
    {
        double total = num_after(m68k, "instructions");
        double distinct = num_after(m68k, "distinct_pcs");
        double untracked = num_after(m68k, "untracked");
        printf("  68K: %.0f instr, %.0f tracked PCs, %.0f untracked\n",
               total, distinct, untracked);
        check(total == 40000.0, "68K total exact when the hash is full");
        check(untracked > 0.0 && distinct + untracked == total,
              "overflow counted as untracked");
    }
    else
        check(0, "overflow report written");
    free(doc);

    /* Stopping: out_mask 0. */
    hc.out_mask = 0;
    check(hotspot_configure(&hc, NULL) == 0 && !hotspotEnabled, "stop");

    /* A JSON request with no path is refused (nothing else to do). */
    hc.out_mask = HOTSPOT_OUT_JSON;
    hc.json_path = "";
    check(hotspot_configure(&hc, NULL) == 0 && !hotspotEnabled,
          "JSON without a path stays off");

    /* Odd local-RAM PCs (a jump can land a RISC on one) are not folded
     * into the even word before them. */
    remove(path);
    memset(&hc, 0, sizeof(hc));
    hc.out_mask  = HOTSPOT_OUT_JSON;
    hc.json_path = path;
    hc.frames    = 1;
    check(hotspot_configure(&hc, NULL) == 1, "configure (odd PCs)");
    for (i = 0; i < 3; i++)
        HOTSPOT_RISC_PC(HOTSPOT_DSP, 0xF1B100, 4);
    for (i = 0; i < 2; i++)
        HOTSPOT_RISC_PC(HOTSPOT_DSP, 0xF1B101, 1);
    HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03201, 0);
    check(hotspot_count(HOTSPOT_DSP, 0xF1B100, &stall) == 3 && stall == 12,
          "even DSP PC keeps its own count");
    check(hotspot_count(HOTSPOT_DSP, 0xF1B101, &stall) == 2 && stall == 2,
          "odd DSP PC counted apart");
    check(hotspot_count(HOTSPOT_GPU, 0xF03201, NULL) == 1
          && hotspot_count(HOTSPOT_GPU, 0xF03200, NULL) == 0,
          "odd GPU PC counted apart");
    end_frames(1);
    doc = slurp(path);
    {
        const char *dsp = doc ? proc_obj(doc, "dsp") : NULL;
        check(dsp && num_after(dsp, "distinct_pcs") == 2.0
              && num_after(dsp, "DSP RAM") == 5.0
              && strstr(dsp, "\"pc\":\"0xF1B101\",\"addr\":15839489,"
                             "\"region\":\"DSP RAM\",\"count\":2") != NULL
              && strstr(dsp, "\"pc\":\"0xF1B100\"") != NULL,
              "odd PC reported at its own address");
    }
    free(doc);

    /* Delay slots: counted at their own PC; their stall ticks, and the
     * issue ticks the model charges the branch for them, come off the
     * branch's charge. */
    check(hotspot_count(HOTSPOT_GPU, 0xF03100, NULL) == 0, "new window");
    hotspot_risc_slot(HOTSPOT_GPU, 0xF03102, 2, 1);   /* jr's slot     */
    HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03100, 6);         /* jr: 3 own     */
    check(hotspot_count(HOTSPOT_GPU, 0xF03102, &stall) == 1 && stall == 2,
          "delay slot counted with its own stalls");
    check(hotspot_count(HOTSPOT_GPU, 0xF03100, &stall) == 1 && stall == 3,
          "branch keeps only its own stalls");
    /* jump B (own 4) -> slot J, itself a taken jump (own 1 + refill 2)
     * -> slot X (1 stall, 1 issue charged by J). */
    hotspot_risc_slot(HOTSPOT_GPU, 0xF03300, 1, 1);   /* X             */
    hotspot_risc_slot(HOTSPOT_GPU, 0xF03202, 1 + 1 + 1 + 2, 1); /* J   */
    HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03200, 4 + 5 + 1); /* B             */
    HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03400, 7);         /* next, no slot */
    check(hotspot_count(HOTSPOT_GPU, 0xF03300, &stall) == 1 && stall == 1,
          "nested slot: its own stall");
    check(hotspot_count(HOTSPOT_GPU, 0xF03202, &stall) == 1 && stall == 3,
          "slot that is a branch: its own stall and refill");
    check(hotspot_count(HOTSPOT_GPU, 0xF03200, &stall) == 1 && stall == 4,
          "outer branch: its own stall");
    check(hotspot_count(HOTSPOT_GPU, 0xF03400, &stall) == 1 && stall == 7,
          "nothing carried to the next instruction");
    hotspot_risc_slot(HOTSPOT_DSP, 0xF1B202, 0, 0);
    HOTSPOT_RISC_PC(HOTSPOT_DSP, 0xF1B200, 0);
    check(hotspot_count(HOTSPOT_DSP, 0xF1B202, NULL) == 1
          && hotspot_count(HOTSPOT_DSP, 0xF1B200, NULL) == 1,
          "untimed DSP slot counted");
    end_frames(1);
    doc = slurp(path);
    {
        const char *g = doc ? proc_obj(doc, "gpu") : NULL;
        check(g && num_after(g, "instructions") == 6.0
              && num_after(g, "stall_ticks") == 2.0 + 3.0 + 1.0 + 3.0 + 4.0 + 7.0,
              "slots in the totals; stall total is the sum of the parts");
    }
    free(doc);
    hotspot_shutdown();

#ifdef HS_TEST_CALLOC_FAIL
    /* A request whose tables cannot be allocated is not remembered: the
     * same request, once memory is there, starts the profiler. */
    hotspot_shutdown();
    memset(&hc, 0, sizeof(hc));
    hc.out_mask = HOTSPOT_OUT_LOG;
    hc.frames   = 1;
    calloc_fails = 1;
    i = hotspot_configure(&hc, count_log);
    calloc_fails = 0;
    check(i == 0 && !hotspotEnabled, "configure fails when tables cannot be allocated");
    check(hotspot_configure(&hc, count_log) == 1 && hotspotEnabled,
          "same request retried after a failed allocation starts the profiler");
    hotspot_shutdown();
#endif

#if defined(HS_TEST_POSIX) && defined(HOTSPOT_TEST_STDIO_FILES)
    {
        /* The stdio fallback moves what is at the path aside when rename()
         * will not replace it (here an empty directory, as on Linux
         * rename() replaces a file).  The name it moves it to must not be
         * one the user already has. */
        const char *dirpath = "test_hotspot.stdio.json";
        const char *keep = "test_hotspot.stdio.json.old";
        /* The first numbered name is a FIFO: probing it by opening it
         * would block the write (Qodo on #1337). */
        const char *fifo = "test_hotspot.stdio.json.0.old";
        struct stat fst;
        char *v;
        FILE *f;

        hotspot_shutdown();
        remove(dirpath);
        rmdir(dirpath);
        check(mkdir(dirpath, 0755) == 0, "stdio: make directory at report path");
        f = fopen(keep, "w");
        if (f)
        {
            fputs("keep", f);
            fclose(f);
        }
        remove(fifo);
        check(mkfifo(fifo, 0600) == 0, "stdio: make a FIFO at <report>.0.old");
        memset(&hc, 0, sizeof(hc));
        hc.out_mask  = HOTSPOT_OUT_JSON;
        hc.json_path = dirpath;
        hc.frames    = 1;
        check(hotspot_configure(&hc, count_log) == 1, "stdio: configure");
        HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03000, 0);
        end_frames(1);
        v = slurp(keep);
        check(v && !strcmp(v, "keep"), "stdio: user's <report>.old left alone");
        free(v);
        doc = slurp(dirpath);
        check(doc && strstr(doc, "\"index\":1") != NULL,
              "stdio: report put in place");
        free(doc);
        check(stat(fifo, &fst) == 0 && S_ISFIFO(fst.st_mode),
              "stdio: FIFO at <report>.0.old left alone, not opened");
        hotspot_shutdown();
        remove(dirpath);
        rmdir(dirpath);
        remove(keep);
        remove(fifo);
    }
#endif

#if defined(HS_TEST_POSIX) && !defined(HOTSPOT_TEST_STDIO_FILES)
    {
        const char *victim = "test_hotspot.victim";
        const char *dirpath = "test_hotspot.dir.json";
        char name[256];
        char *v;
        unsigned seq;
        FILE *f;
        struct stat st;

        /* A symlink planted under the old fixed temporary name, and under
         * every other name the new scheme would try, is never written
         * through. */
        hotspot_shutdown();                /* a fresh run: window 1 next */
        remove(path);
        f = fopen(victim, "w");
        if (f)
        {
            fputs("keep", f);
            fclose(f);
        }
        sprintf(name, "%s.tmp", path);
        remove(name);
        check(symlink(victim, name) == 0, "plant symlink at old temp name");
        for (seq = 0; seq < 400; seq += 2)
        {
            sprintf(name, "%s.%lu-%u.tmp", path, (unsigned long)getpid(), seq);
            remove(name);
            if (symlink(victim, name) != 0)
                break;
        }
        memset(&hc, 0, sizeof(hc));
        hc.out_mask  = HOTSPOT_OUT_JSON;
        hc.json_path = path;
        hc.frames    = 1;
        check(hotspot_configure(&hc, count_log) == 1, "configure (symlinks)");
        HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03000, 0);
        end_frames(1);
        HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03000, 0);
        end_frames(1);                     /* two writes: one meets a link */
        v = slurp(victim);
        check(v && !strcmp(v, "keep"), "symlink target left untouched");
        free(v);
        doc = slurp(path);
        check(doc && strstr(doc, "\"index\":2") != NULL,
              "report written past the planted symlinks");
        free(doc);
        check(lstat(path, &st) == 0 && S_ISREG(st.st_mode),
              "report is a regular file");
        check(count_files("test_hotspot.tmp.json.") == 0,
              "no temporary file left behind");
        hotspot_shutdown();
        sprintf(name, "%s.tmp", path);
        remove(name);
        for (seq = 0; seq < 400; seq += 2)
        {
            sprintf(name, "%s.%lu-%u.tmp", path, (unsigned long)getpid(), seq);
            remove(name);
        }
        remove(victim);

        /* When the new report cannot be put in place, what is at the path
         * stays: here an empty directory, which rename() will not replace
         * and the old fallback deleted. */
        rmdir(dirpath);
        check(mkdir(dirpath, 0755) == 0, "make directory at report path");
        memset(&hc, 0, sizeof(hc));
        hc.out_mask  = HOTSPOT_OUT_JSON;
        hc.json_path = dirpath;
        hc.frames    = 1;
        last_log[0] = '\0';
        check(hotspot_configure(&hc, count_log) == 1, "configure (dir path)");
        HOTSPOT_RISC_PC(HOTSPOT_GPU, 0xF03000, 0);
        end_frames(1);
        check(stat(dirpath, &st) == 0 && S_ISDIR(st.st_mode),
              "existing entry kept when replacing fails");
        check(strstr(last_log, "could not write") != NULL,
              "failure logged, JSON output off");
        check(count_files("test_hotspot.dir.json.") == 0,
              "failed write leaves no temporary file");
        hotspot_shutdown();
        rmdir(dirpath);
    }
#endif

    remove(path);
    printf("%s: %d failure(s)\n", fails ? "FAIL" : "OK", fails);
    return fails ? 1 : 0;
}
