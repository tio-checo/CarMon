/*
 * Analyze Inj1, Inj2, Inj3, and Inj4 feedback corrections across the
 * canonical CarMon RAV4 sd1..sd6 log history. The program reports warm-idle
 * distributions, cold-idle distributions, yearly trends, recent monthly
 * trends, and the latest qualifying correction tuple. It is optimized for the
 * roughly 100 million-row data set and reads the source logs without changing
 * them.
 *
 * Build from the CarMon project directory:
 *   cc -O3 -Wall -Wextra -o obd_injector_analysis obd_injector_analysis.c -lm
 *
 * Run:
 *   ./obd_injector_analysis
 *
 * The current source uses this read-only log root:
 *   /Volumes/TRANSCEND/projects/CarMon/namery/obd-log/rav4
 *
 * Redirect stdout if a persistent result is wanted:
 *   ./obd_injector_analysis > injector-summary.tsv
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <glob.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NCAT 5
#define NY 13
#define NCYL 4
#define VMIN -64
#define VMAX 191
#define NV (VMAX - VMIN + 1)

enum { RAW_IDLE, STABLE5, STABLE15, WARM_RUNNING, COLD_IDLE };
static const char *catname[NCAT] = {
    "warm_idle_raw", "warm_idle_5s", "warm_idle_15s",
    "warm_running", "cold_idle_raw"
};

typedef struct {
    unsigned long long n;
    long double sum, sumabs;
    unsigned long long hist[NV];
    unsigned long long low3, high3, low5, high5;
    int minv, maxv;
} Stat;

typedef struct {
    unsigned long long tuples, any3, any5;
    unsigned long long sumhist[1025];
    double longest_idle;
} Group;

static Stat stats[NCAT][NY][NCYL];
static Group groups[NCAT][NY];
static Stat month2026[13][NCYL];

static int split_fields(char *line, char **f, int cap) {
    int n = 0;
    char *p = line;
    if (cap == 0) return 0;
    f[n++] = p;
    while (*p) {
        if (*p == '\t') {
            *p = '\0';
            if (n < cap) f[n++] = p + 1;
        } else if (*p == '\n' || *p == '\r') {
            *p = '\0';
            break;
        }
        p++;
    }
    return n;
}

static int find_col(char **f, int n, const char *name) {
    for (int i = 0; i < n; i++) if (strcmp(f[i], name) == 0) return i;
    return -1;
}

static int get_year(const char *path) {
    size_t n = strlen(path);
    for (size_t i = 0; i + 8 <= n; i++) {
        if (path[i] == '2' && path[i+1] == '0') {
            int ok = 1;
            for (int j = 0; j < 8; j++) if (!isdigit((unsigned char)path[i+j])) ok = 0;
            if (ok) {
                int y = (path[i]-'0')*1000 + (path[i+1]-'0')*100 +
                        (path[i+2]-'0')*10 + path[i+3]-'0';
                if (y >= 2015 && y <= 2026) return y;
            }
        }
    }
    return 0;
}

static int get_month(const char *path) {
    size_t n = strlen(path);
    for (size_t i = 0; i + 8 <= n; i++) {
        if (path[i] == '2' && path[i+1] == '0') {
            int ok = 1;
            for (int j = 0; j < 8; j++) if (!isdigit((unsigned char)path[i+j])) ok = 0;
            if (ok) {
                int m = (path[i+4]-'0')*10 + path[i+5]-'0';
                if (m >= 1 && m <= 12) return m;
            }
        }
    }
    return 0;
}

static void add_to(Stat *s, int v) {
    if (v < VMIN || v > VMAX) return;
    if (s->n == 0) s->minv = s->maxv = v;
    if (v < s->minv) s->minv = v;
    if (v > s->maxv) s->maxv = v;
    s->n++;
    s->sum += v;
    s->sumabs += v < 0 ? -v : v;
    s->hist[v - VMIN]++;
    if (v < -3) s->low3++;
    if (v > 3) s->high3++;
    if (v < -5) s->low5++;
    if (v > 5) s->high5++;
}

static void add_stat(int cat, int yi, int cyl, int v) {
    Stat *s = &stats[cat][yi][cyl];
    add_to(s, v);
}

static void add_tuple(int cat, int yi, int v[4]) {
    Group *g = &groups[cat][yi];
    g->tuples++;
    int any3 = 0, any5 = 0, sum = 0;
    for (int c = 0; c < 4; c++) {
        add_stat(cat, yi, c, v[c]);
        if (abs(v[c]) > 3) any3 = 1;
        if (abs(v[c]) > 5) any5 = 1;
        sum += v[c];
    }
    g->any3 += any3;
    g->any5 += any5;
    if (sum >= -256 && sum <= 768) g->sumhist[sum + 256]++;
}

static int quantile(const Stat *s, double p) {
    unsigned long long target = (unsigned long long)ceil(s->n * p);
    if (target < 1) target = 1;
    unsigned long long acc = 0;
    for (int i = 0; i < NV; i++) {
        acc += s->hist[i];
        if (acc >= target) return i + VMIN;
    }
    return VMAX;
}

static int sum_quantile(const Group *g, double p) {
    unsigned long long target = (unsigned long long)ceil(g->tuples * p);
    if (target < 1) target = 1;
    unsigned long long acc = 0;
    for (int i = 0; i < 1025; i++) {
        acc += g->sumhist[i];
        if (acc >= target) return i - 256;
    }
    return 768;
}

static void emit(int cat, int yi, int cyl) {
    Stat *s = &stats[cat][yi][cyl];
    if (!s->n) return;
    const char *ylabel = yi == 0 ? "unknown" : NULL;
    char ybuf[16];
    if (!ylabel) { snprintf(ybuf, sizeof ybuf, "%d", yi + 2014); ylabel = ybuf; }
    printf("STAT\t%s\t%s\t%d\t%llu\t%.3Lf\t%.3Lf\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%.5f\t%.5f\t%.5f\t%.5f\n",
           catname[cat], ylabel, cyl + 1, s->n, s->sum/s->n, s->sumabs/s->n,
           quantile(s,.05), quantile(s,.25), quantile(s,.50), quantile(s,.75),
           quantile(s,.95), s->minv, s->maxv,
           (double)s->low3/s->n, (double)s->high3/s->n,
           (double)s->low5/s->n, (double)s->high5/s->n);
}

int main(void) {
    glob_t gl;
    const char *pat = "/Volumes/TRANSCEND/projects/CarMon/namery/obd-log/rav4/sd[1-6]/txt/*.txt";
    if (glob(pat, 0, NULL, &gl) != 0) {
        fprintf(stderr, "No files matched\n");
        return 1;
    }

    char *line = NULL;
    size_t cap = 0;
    unsigned long long files = 0, rows = 0;
    char latest_file[1024] = "";
    double latest_t = 0;
    int latest_v[4] = {0}, latest_year = 0;
    double latest_water = 0, latest_rpm = 0;

    for (size_t fi = 0; fi < gl.gl_pathc; fi++) {
        FILE *fp = fopen(gl.gl_pathv[fi], "r");
        if (!fp) continue;
        files++;
        if (getline(&line, &cap, fp) < 0) { fclose(fp); continue; }
        char *hf[80];
        int hn = split_fields(line, hf, 80);
        int it = find_col(hf,hn,"Time[s]"), irpm=find_col(hf,hn,"RPM[-]"),
            ispeed=find_col(hf,hn,"SPEED[km/h]"), iw=find_col(hf,hn,"WATER[stC]"),
            igas=find_col(hf,hn,"GASd[%]"), irs=find_col(hf,hn,"DPFrs[-]"),
            ii[4] = {find_col(hf,hn,"Inj1[-]"),find_col(hf,hn,"Inj2[-]"),
                     find_col(hf,hn,"Inj3[-]"),find_col(hf,hn,"Inj4[-]")};
        if (it<0||irpm<0||ispeed<0||iw<0||igas<0||ii[0]<0||ii[1]<0||ii[2]<0||ii[3]<0) {
            fclose(fp); continue;
        }
        int year = get_year(gl.gl_pathv[fi]);
        int month = get_month(gl.gl_pathv[fi]);
        int yi = year ? year - 2014 : 0;
        double idle_start = -1, prev_t = -1;
        int prev_idle = 0;
        long last_sec[NCAT];
        for (int c=0;c<NCAT;c++) last_sec[c] = -1;

        while (getline(&line, &cap, fp) >= 0) {
            rows++;
            char *f[80];
            int nf = split_fields(line, f, 80);
            int maxidx = ii[3];
            if (it>maxidx)maxidx=it; if(irpm>maxidx)maxidx=irpm;
            if(ispeed>maxidx)maxidx=ispeed; if(iw>maxidx)maxidx=iw;
            if(igas>maxidx)maxidx=igas; if(irs>maxidx)maxidx=irs;
            if (nf <= maxidx || !f[it][0] || !f[irpm][0] || !f[ispeed][0] ||
                !f[iw][0] || !f[igas][0] || !f[ii[0]][0] || !f[ii[1]][0] ||
                !f[ii[2]][0] || !f[ii[3]][0]) continue;

            double t=atof(f[it]), rpm=atof(f[irpm]), speed=atof(f[ispeed]);
            double water=atof(f[iw]), gas=atof(f[igas]);
            int v[4] = {atoi(f[ii[0]]),atoi(f[ii[1]]),atoi(f[ii[2]]),atoi(f[ii[3]])};
            int regen = (irs >= 0 && irs < nf && f[irs][0]) ? atof(f[irs]) >= 0.5 : 0;
            /* This Toyota PID has an observed no-pedal baseline near 16. */
            int idle = !regen && rpm>=650 && rpm<=950 && speed<=1 && gas<=20;
            int warm_idle = idle && water>=80;
            int cold_idle = idle && water>=20 && water<60;
            int warm_running = !regen && rpm>=600 && water>=80;

            if (warm_idle) {
                if (!prev_idle || prev_t < 0 || t < prev_t || t-prev_t > 0.5) idle_start=t;
                double dur = t-idle_start;
                if (dur > groups[RAW_IDLE][yi].longest_idle) groups[RAW_IDLE][yi].longest_idle=dur;
                int sec=(int)floor(t);
                if (sec != last_sec[RAW_IDLE]) { add_tuple(RAW_IDLE,yi,v); last_sec[RAW_IDLE]=sec; }
                if (dur>=5 && sec != last_sec[STABLE5]) { add_tuple(STABLE5,yi,v); last_sec[STABLE5]=sec; }
                if (dur>=15 && sec != last_sec[STABLE15]) {
                    add_tuple(STABLE15,yi,v);
                    if (year == 2026 && month >= 1 && month <= 12)
                        for (int c=0;c<4;c++) add_to(&month2026[month][c],v[c]);
                    last_sec[STABLE15]=sec;
                }
                strncpy(latest_file, gl.gl_pathv[fi], sizeof(latest_file)-1);
                latest_t=t; latest_year=year; latest_water=water; latest_rpm=rpm;
                memcpy(latest_v,v,sizeof(v));
            } else {
                idle_start=-1;
            }

            int sec=(int)floor(t);
            if (warm_running && sec != last_sec[WARM_RUNNING]) {
                add_tuple(WARM_RUNNING,yi,v); last_sec[WARM_RUNNING]=sec;
            }
            if (cold_idle && sec != last_sec[COLD_IDLE]) {
                add_tuple(COLD_IDLE,yi,v); last_sec[COLD_IDLE]=sec;
            }
            prev_idle=warm_idle; prev_t=t;
        }
        fclose(fp);
    }

    puts("COLS\tcategory\tyear\tcyl\tseconds\tmean\tmean_abs\tp05\tp25\tmedian\tp75\tp95\tmin\tmax\tfrac_lt_-3\tfrac_gt_3\tfrac_lt_-5\tfrac_gt_5");
    for (int cat=0;cat<NCAT;cat++) for(int yi=0;yi<NY;yi++)
        for(int c=0;c<NCYL;c++) emit(cat,yi,c);
    for (int cat=0;cat<NCAT;cat++) for(int yi=0;yi<NY;yi++) {
        Group *g=&groups[cat][yi]; if(!g->tuples)continue;
        printf("GROUP\t%s\t%s%d\t%llu\t%.5f\t%.5f\t%d\t%d\t%d\t%.1f\n",
               catname[cat], yi?"":"unknown", yi?yi+2014:0, g->tuples,
               (double)g->any3/g->tuples, (double)g->any5/g->tuples,
               sum_quantile(g,.05),sum_quantile(g,.50),sum_quantile(g,.95),
               g->longest_idle);
    }
    for (int m=1;m<=12;m++) for(int c=0;c<4;c++) {
        Stat *s=&month2026[m][c]; if(!s->n)continue;
        printf("MONTH\t2026-%02d\t%d\t%llu\t%.3Lf\t%d\t%d\t%d\t%.5f\t%.5f\n",
               m,c+1,s->n,s->sum/s->n,quantile(s,.05),quantile(s,.50),
               quantile(s,.95),(double)(s->low3+s->high3)/s->n,
               (double)(s->low5+s->high5)/s->n);
    }
    printf("LATEST\t%s\t%.1f\t%d\t%.0f\t%.0f\t%d\t%d\t%d\t%d\n",
           latest_file, latest_t, latest_year, latest_water, latest_rpm,
           latest_v[0],latest_v[1],latest_v[2],latest_v[3]);
    fprintf(stderr,"files=%llu rows=%llu\n",files,rows);
    free(line); globfree(&gl); return 0;
}

