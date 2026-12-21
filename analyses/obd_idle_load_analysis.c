/*
 * Analyze long-term calculated engine load at warm, stationary idle in the
 * CarMon RAV4 OBD logs. It reads the canonical sd1..sd6 history, rejects DPF
 * regeneration, ignores the first 15 seconds of every idle period, samples
 * once per second, and prints yearly and recent monthly TSV summaries.
 * Auxiliary RPM, MAF, rail-pressure, voltage, intake-temperature, and DPF
 * differential-pressure means and intake-temperature-matched yearly cohorts
 * are included to help identify confounding operating-condition changes.
 *
 * Build from the CarMon project directory:
 *   cc -O3 -Wall -Wextra -o obd_idle_load_analysis obd_idle_load_analysis.c -lm
 *
 * Run with the default log directory:
 *   ./obd_idle_load_analysis
 *
 * Run with another RAV4 log root containing sd1..sd6/txt directories:
 *   ./obd_idle_load_analysis /path/to/rav4
 *
 * The program is read-only with respect to the logs. Redirect stdout if a
 * persistent TSV result is wanted:
 *   ./obd_idle_load_analysis > idle-load-summary.tsv
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <glob.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define YEAR_FIRST 2015
#define YEAR_LAST 2026
#define YEAR_SLOTS (YEAR_LAST - YEAR_FIRST + 2)
#define LOAD_BINS 101

typedef struct {
    unsigned long long n;
    unsigned long long hist[LOAD_BINS];
    unsigned long long ge30, ge40, ge50;
    long double load_sum;
    double load_min, load_max;

    unsigned long long rpm_n, maf_n, rail_n, volt_n, airt_n, dpf_n;
    long double rpm_sum, maf_sum, rail_sum, volt_sum, airt_sum, dpf_sum;

    unsigned long long episodes;
    unsigned long long episode_median_hist[LOAD_BINS];
    double longest_idle_s;
} Summary;

static Summary yearly[YEAR_SLOTS];
static Summary monthly[3][12]; /* 2024, 2025, and 2026 */
static Summary base_yearly[YEAR_SLOTS]; /* tighter 780-820 RPM subset */
static Summary temperature_yearly[4][YEAR_SLOTS];

static int split_fields(char *line, char **fields, int capacity) {
    int count = 0;
    char *p = line;
    if (capacity <= 0) return 0;
    fields[count++] = p;
    while (*p) {
        if (*p == '\t') {
            *p = '\0';
            if (count < capacity) fields[count++] = p + 1;
        } else if (*p == '\r' || *p == '\n') {
            *p = '\0';
            break;
        }
        p++;
    }
    return count;
}

static int find_column(char **fields, int count, const char *name) {
    for (int i = 0; i < count; i++) {
        if (strcmp(fields[i], name) == 0) return i;
    }
    return -1;
}

static int parse_date(const char *path, int *year, int *month) {
    size_t length = strlen(path);
    for (size_t i = 0; i + 8 <= length; i++) {
        if (path[i] != '2' || path[i + 1] != '0') continue;
        int all_digits = 1;
        for (int j = 0; j < 8; j++) {
            if (!isdigit((unsigned char)path[i + j])) all_digits = 0;
        }
        if (!all_digits) continue;
        int y = (path[i] - '0') * 1000 + (path[i + 1] - '0') * 100 +
                (path[i + 2] - '0') * 10 + path[i + 3] - '0';
        int m = (path[i + 4] - '0') * 10 + path[i + 5] - '0';
        if (y >= YEAR_FIRST && y <= YEAR_LAST && m >= 1 && m <= 12) {
            *year = y;
            *month = m;
            return 1;
        }
    }
    *year = 0;
    *month = 0;
    return 0;
}

static int year_slot(int year) {
    return year >= YEAR_FIRST && year <= YEAR_LAST ? year - YEAR_FIRST + 1 : 0;
}

static void add_value(Summary *s, double load, double rpm,
                      const char *maf, const char *rail, const char *volt,
                      const char *airt, const char *dpf) {
    int load_bin = (int)lround(load);
    if (load_bin < 0) load_bin = 0;
    if (load_bin > 100) load_bin = 100;

    if (s->n == 0) s->load_min = s->load_max = load;
    if (load < s->load_min) s->load_min = load;
    if (load > s->load_max) s->load_max = load;
    s->n++;
    s->hist[load_bin]++;
    s->load_sum += load;
    if (load >= 30) s->ge30++;
    if (load >= 40) s->ge40++;
    if (load >= 50) s->ge50++;

    s->rpm_n++;
    s->rpm_sum += rpm;
    if (maf && *maf) { s->maf_n++; s->maf_sum += atof(maf); }
    if (rail && *rail) { s->rail_n++; s->rail_sum += atof(rail); }
    if (volt && *volt) { s->volt_n++; s->volt_sum += atof(volt); }
    if (airt && *airt) { s->airt_n++; s->airt_sum += atof(airt); }
    if (dpf && *dpf) { s->dpf_n++; s->dpf_sum += atof(dpf); }
}

static int quantile(const unsigned long long hist[LOAD_BINS],
                    unsigned long long n, double fraction) {
    unsigned long long target = (unsigned long long)ceil(n * fraction);
    if (target < 1) target = 1;
    unsigned long long cumulative = 0;
    for (int value = 0; value < LOAD_BINS; value++) {
        cumulative += hist[value];
        if (cumulative >= target) return value;
    }
    return 100;
}

static void finish_episode(Summary *s,
                           unsigned long long episode_hist[LOAD_BINS],
                           unsigned long long episode_n, double duration) {
    if (duration > s->longest_idle_s) s->longest_idle_s = duration;
    if (!episode_n) return;
    int median = quantile(episode_hist, episode_n, 0.5);
    s->episodes++;
    s->episode_median_hist[median]++;
}

static double optional_mean(long double sum, unsigned long long n) {
    return n ? (double)(sum / n) : NAN;
}

static void print_summary(const char *kind, const char *period,
                          const Summary *s) {
    if (!s->n) return;
    int episode_p25 = s->episodes ?
        quantile(s->episode_median_hist, s->episodes, 0.25) : -1;
    int episode_p50 = s->episodes ?
        quantile(s->episode_median_hist, s->episodes, 0.50) : -1;
    int episode_p75 = s->episodes ?
        quantile(s->episode_median_hist, s->episodes, 0.75) : -1;

    printf("%s\t%s\t%llu\t%.3Lf\t%d\t%d\t%d\t%d\t%d\t%.0f\t%.0f"
           "\t%.5f\t%.5f\t%.5f\t%.2f\t%.3f\t%.3f\t%.3f\t%.2f\t%.3f"
           "\t%llu\t%d\t%d\t%d\t%.1f\n",
           kind, period, s->n, s->load_sum / s->n,
           quantile(s->hist, s->n, 0.05),
           quantile(s->hist, s->n, 0.25),
           quantile(s->hist, s->n, 0.50),
           quantile(s->hist, s->n, 0.75),
           quantile(s->hist, s->n, 0.95), s->load_min, s->load_max,
           (double)s->ge30 / s->n, (double)s->ge40 / s->n,
           (double)s->ge50 / s->n,
           optional_mean(s->rpm_sum, s->rpm_n),
           optional_mean(s->maf_sum, s->maf_n),
           optional_mean(s->rail_sum, s->rail_n),
           optional_mean(s->volt_sum, s->volt_n),
           optional_mean(s->airt_sum, s->airt_n),
           optional_mean(s->dpf_sum, s->dpf_n),
           s->episodes, episode_p25, episode_p50, episode_p75,
           s->longest_idle_s);
}

int main(int argc, char **argv) {
    const char *root = argc > 1 ? argv[1] :
        "/Volumes/TRANSCEND/projects/CarMon/namery/obd-log/rav4";
    char pattern[4096];
    snprintf(pattern, sizeof pattern, "%s/sd[1-6]/txt/*.txt", root);

    glob_t paths;
    if (glob(pattern, 0, NULL, &paths) != 0) {
        fprintf(stderr, "No logs matched %s\n", pattern);
        return 1;
    }

    char *line = NULL;
    size_t line_capacity = 0;
    unsigned long long files = 0, rows = 0;

    for (size_t file_index = 0; file_index < paths.gl_pathc; file_index++) {
        FILE *fp = fopen(paths.gl_pathv[file_index], "r");
        if (!fp) continue;
        files++;
        if (getline(&line, &line_capacity, fp) < 0) {
            fclose(fp);
            continue;
        }

        char *header[80];
        int header_count = split_fields(line, header, 80);
        int time_i = find_column(header, header_count, "Time[s]");
        int rpm_i = find_column(header, header_count, "RPM[-]");
        int load_i = find_column(header, header_count, "LOAD[%]");
        int speed_i = find_column(header, header_count, "SPEED[km/h]");
        int water_i = find_column(header, header_count, "WATER[stC]");
        int gas_i = find_column(header, header_count, "GASd[%]");
        int regen_i = find_column(header, header_count, "DPFrs[-]");
        int maf_i = find_column(header, header_count, "MAF[g/s]");
        int rail_i = find_column(header, header_count, "RAIL[MPa]");
        int volt_i = find_column(header, header_count, "VOLT[V]");
        if (volt_i < 0) volt_i = find_column(header, header_count, "Vst[V]");
        int airt_i = find_column(header, header_count, "AIRt[stC]");
        int dpf_i = find_column(header, header_count, "DPFdp[kPa]");

        if (time_i < 0 || rpm_i < 0 || load_i < 0 || speed_i < 0 ||
            water_i < 0 || gas_i < 0) {
            fclose(fp);
            continue;
        }

        int year, month;
        parse_date(paths.gl_pathv[file_index], &year, &month);
        int ys = year_slot(year);
        Summary *month_summary = NULL;
        if (year >= 2024 && year <= 2026 && month >= 1 && month <= 12)
            month_summary = &monthly[year - 2024][month - 1];

        double idle_start = -1.0, previous_time = -1.0;
        int was_idle = 0;
        long last_sample_second = -1;
        unsigned long long episode_hist[LOAD_BINS] = {0};
        unsigned long long episode_n = 0;

        while (getline(&line, &line_capacity, fp) >= 0) {
            rows++;
            char *field[80];
            int field_count = split_fields(line, field, 80);
            int required_max = time_i;
            int required[] = {rpm_i, load_i, speed_i, water_i, gas_i};
            for (size_t i = 0; i < sizeof required / sizeof required[0]; i++)
                if (required[i] > required_max) required_max = required[i];
            if (field_count <= required_max || !field[time_i][0] ||
                !field[rpm_i][0] || !field[load_i][0] ||
                !field[speed_i][0] || !field[water_i][0] ||
                !field[gas_i][0]) continue;

            double time = atof(field[time_i]);
            double rpm = atof(field[rpm_i]);
            double load = atof(field[load_i]);
            double speed = atof(field[speed_i]);
            double water = atof(field[water_i]);
            double gas = atof(field[gas_i]);
            int regenerating = regen_i >= 0 && regen_i < field_count &&
                field[regen_i][0] && atof(field[regen_i]) >= 0.5;

            int idle = !regenerating && water >= 80 && rpm >= 650 &&
                rpm <= 950 && speed <= 1 && gas <= 20;

            if (idle) {
                if (!was_idle || previous_time < 0 || time < previous_time ||
                    time - previous_time > 0.5) {
                    if (was_idle) {
                        finish_episode(&yearly[ys], episode_hist, episode_n,
                                       previous_time - idle_start);
                    }
                    memset(episode_hist, 0, sizeof episode_hist);
                    episode_n = 0;
                    idle_start = time;
                    last_sample_second = -1;
                }

                double duration = time - idle_start;
                if (duration >= 15 && (long)floor(time) != last_sample_second) {
                    last_sample_second = (long)floor(time);
                    const char *maf = maf_i >= 0 && maf_i < field_count ? field[maf_i] : NULL;
                    const char *rail = rail_i >= 0 && rail_i < field_count ? field[rail_i] : NULL;
                    const char *volt = volt_i >= 0 && volt_i < field_count ? field[volt_i] : NULL;
                    const char *airt = airt_i >= 0 && airt_i < field_count ? field[airt_i] : NULL;
                    const char *dpf = dpf_i >= 0 && dpf_i < field_count ? field[dpf_i] : NULL;
                    add_value(&yearly[ys], load, rpm, maf, rail, volt, airt, dpf);
                    if (month_summary)
                        add_value(month_summary, load, rpm, maf, rail, volt, airt, dpf);
                    if (rpm >= 780 && rpm <= 820)
                        add_value(&base_yearly[ys], load, rpm, maf, rail, volt, airt, dpf);
                    if (airt && *airt) {
                        double intake_temperature = atof(airt);
                        int temperature_band = intake_temperature < 15 ? 0 :
                            intake_temperature < 25 ? 1 :
                            intake_temperature < 35 ? 2 : 3;
                        add_value(&temperature_yearly[temperature_band][ys],
                                  load, rpm, maf, rail, volt, airt, dpf);
                    }
                    int bin = (int)lround(load);
                    if (bin < 0) bin = 0;
                    if (bin > 100) bin = 100;
                    episode_hist[bin]++;
                    episode_n++;
                }
            } else if (was_idle) {
                finish_episode(&yearly[ys], episode_hist, episode_n,
                               previous_time - idle_start);
                memset(episode_hist, 0, sizeof episode_hist);
                episode_n = 0;
                idle_start = -1;
                last_sample_second = -1;
            }

            was_idle = idle;
            previous_time = time;
        }

        if (was_idle) {
            finish_episode(&yearly[ys], episode_hist, episode_n,
                           previous_time - idle_start);
        }
        fclose(fp);
    }

    puts("kind\tperiod\tseconds\tload_mean\tload_p05\tload_p25\tload_median"
         "\tload_p75\tload_p95\tload_min\tload_max\tfrac_ge30\tfrac_ge40"
         "\tfrac_ge50\trpm_mean\tmaf_mean\trail_mean\tvolt_mean\tairt_mean"
         "\tdpfdp_mean\tepisodes\tepisode_median_p25\tepisode_median_p50"
         "\tepisode_median_p75\tlongest_idle_s");

    for (int y = YEAR_FIRST; y <= YEAR_LAST; y++) {
        char period[16];
        snprintf(period, sizeof period, "%d", y);
        print_summary("warm_idle", period, &yearly[year_slot(y)]);
        print_summary("base_idle_780_820rpm", period,
                      &base_yearly[year_slot(y)]);
        print_summary("airt_below_15C", period,
                      &temperature_yearly[0][year_slot(y)]);
        print_summary("airt_15_25C", period,
                      &temperature_yearly[1][year_slot(y)]);
        print_summary("airt_25_35C", period,
                      &temperature_yearly[2][year_slot(y)]);
        print_summary("airt_35C_and_above", period,
                      &temperature_yearly[3][year_slot(y)]);
    }
    print_summary("warm_idle", "unknown-date", &yearly[0]);

    for (int y = 2024; y <= 2026; y++) {
        for (int m = 1; m <= 12; m++) {
            char period[16];
            snprintf(period, sizeof period, "%d-%02d", y, m);
            print_summary("month", period, &monthly[y - 2024][m - 1]);
        }
    }

    fprintf(stderr, "Processed %llu files and %llu data rows.\n", files, rows);
    free(line);
    globfree(&paths);
    return 0;
}
