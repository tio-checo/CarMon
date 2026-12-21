# Analyze Inj1..Inj4 correction distributions at warm and cold idle in
# CarMon tab-delimited logs. This was the original portable AWK prototype used
# while developing the faster C analyzer. It is retained as a readable
# cross-check, but it is substantially slower on the full 11 GB history.
#
# Run from the CarMon project directory:
#   awk -f obd_injector_analysis.awk \
#     /Volumes/TRANSCEND/projects/CarMon/namery/obd-log/rav4/sd[1-6]/txt/*.txt
#
# Redirect stdout if a persistent result is wanted:
#   awk -f obd_injector_analysis.awk /path/to/rav4/sd[1-6]/txt/*.txt \
#     > injector-summary-awk.tsv
#
# The input logs are only read; the script does not modify them.

BEGIN {
    FS = "\t"
    OFS = "\t"
}

function add(group, cyl, value, key) {
    value += 0
    key = group SUBSEP cyl
    count[key]++
    sum[key] += value
    sumabs[key] += (value < 0 ? -value : value)
    hist[key SUBSEP value]++
    if (!(key in minv) || value < minv[key]) minv[key] = value
    if (!(key in maxv) || value > maxv[key]) maxv[key] = value
    if (value < -3 || value > 3) outside3[key]++
    if (value < -5 || value > 5) outside5[key]++
}

function emit(group, cyl, key, n, target, acc, v, q05, q25, q50, q75, q95) {
    key = group SUBSEP cyl
    n = count[key]
    if (!n) return

    target = n * 0.05; acc = 0
    for (v = -64; v <= 191; v++) {
        acc += hist[key SUBSEP v]
        if (q05 == "" && acc >= target) q05 = v
        if (q25 == "" && acc >= n * 0.25) q25 = v
        if (q50 == "" && acc >= n * 0.50) q50 = v
        if (q75 == "" && acc >= n * 0.75) q75 = v
        if (q95 == "" && acc >= n * 0.95) q95 = v
    }

    print "STAT", group, cyl, n, sprintf("%.3f", sum[key] / n), \
          sprintf("%.3f", sumabs[key] / n), q05, q25, q50, q75, q95, \
          minv[key], maxv[key], sprintf("%.4f", outside3[key] / n), \
          sprintf("%.4f", outside5[key] / n)
}

FNR == 1 {
    delete col
    for (i = 1; i <= NF; i++) col[$i] = i
    usable = (("Time[s]" in col) && ("RPM[-]" in col) &&
              ("SPEED[km/h]" in col) && ("WATER[stC]" in col) &&
              ("GASd[%]" in col) && ("Inj1[-]" in col) &&
              ("Inj2[-]" in col) && ("Inj3[-]" in col) &&
              ("Inj4[-]" in col))
    if (match(FILENAME, /20[0-9][0-9][01][0-9][0-3][0-9]/))
        year = substr(FILENAME, RSTART, 4) + 0
    else
        year = 0
    if (year < 2015 || year > 2026) year = 0
    stable_start = -1
    prev_t = -1000
    prev_cond = 0
    last_sample_sec = -1
    next
}

!usable { next }

{
    t = $(col["Time[s]"]) + 0
    rpm = $(col["RPM[-]"]) + 0
    speed = $(col["SPEED[km/h]"]) + 0
    water = $(col["WATER[stC]"]) + 0
    gas = $(col["GASd[%]"]) + 0
    i1s = $(col["Inj1[-]"])
    i2s = $(col["Inj2[-]"])
    i3s = $(col["Inj3[-]"])
    i4s = $(col["Inj4[-]"])

    valid_inj = (i1s != "" && i2s != "" && i3s != "" && i4s != "")
    regen_ok = 1
    if ("DPFrs[-]" in col) {
        rs = $(col["DPFrs[-]"])
        regen_ok = (rs == "" || (rs + 0) < 0.5)
    }

    base = valid_inj && regen_ok && rpm >= 650 && rpm <= 950 && \
           speed <= 1 && gas <= 20
    warm = base && water >= 80
    cold = base && water >= 20 && water < 60
    cond = warm || cold

    if (cond) {
        if (!prev_cond || t < prev_t || t - prev_t > 0.5 ||
            (warm && phase != "warm") || (cold && phase != "cold")) {
            stable_start = t
            last_sample_sec = -1
        }
        phase = warm ? "warm" : "cold"
        if (t - stable_start >= 20 && int(t) != last_sample_sec) {
            last_sample_sec = int(t)
            grp = phase ":" (year ? year : "unknown")
            add(grp, 1, i1s)
            add(grp, 2, i2s)
            add(grp, 3, i3s)
            add(grp, 4, i4s)
            add(phase ":all", 1, i1s)
            add(phase ":all", 2, i2s)
            add(phase ":all", 3, i3s)
            add(phase ":all", 4, i4s)

            if (warm) {
                warm_seconds++
                sum4 = (i1s + 0) + (i2s + 0) + (i3s + 0) + (i4s + 0)
                sum4hist[sum4]++
                if ((i1s < -3 || i1s > 3) || (i2s < -3 || i2s > 3) ||
                    (i3s < -3 || i3s > 3) || (i4s < -3 || i4s > 3))
                    any_out3++
                if ((i1s < -5 || i1s > 5) || (i2s < -5 || i2s > 5) ||
                    (i3s < -5 || i3s > 5) || (i4s < -5 || i4s > 5))
                    any_out5++

                latest_file = FILENAME
                latest_t = t
                latest_year = year
                latest_water = water
                latest_rpm = rpm
                latest_i1 = i1s
                latest_i2 = i2s
                latest_i3 = i3s
                latest_i4 = i4s
            }
        }
    } else {
        stable_start = -1
        last_sample_sec = -1
    }

    prev_cond = cond
    prev_t = t
}

END {
    print "COLUMNS", "kind", "group", "cylinder", "seconds", "mean", \
          "mean_abs", "p05", "p25", "median", "p75", "p95", "min", \
          "max", "frac_abs_gt3", "frac_abs_gt5"
    for (y = 2015; y <= 2026; y++)
        for (c = 1; c <= 4; c++) emit("warm:" y, c)
    for (c = 1; c <= 4; c++) emit("warm:unknown", c)
    for (c = 1; c <= 4; c++) emit("warm:all", c)
    for (y = 2015; y <= 2026; y++)
        for (c = 1; c <= 4; c++) emit("cold:" y, c)
    for (c = 1; c <= 4; c++) emit("cold:unknown", c)
    for (c = 1; c <= 4; c++) emit("cold:all", c)

    if (warm_seconds > 0)
        print "GLOBAL", "warm_seconds", warm_seconds, "any_out3", \
              sprintf("%.4f", any_out3 / warm_seconds), "any_out5", \
              sprintf("%.4f", any_out5 / warm_seconds)
    else
        print "GLOBAL", "warm_seconds", 0, "any_out3", "n/a", \
              "any_out5", "n/a"
    print "LATEST", latest_file, latest_t, latest_year, latest_water, latest_rpm, \
          latest_i1, latest_i2, latest_i3, latest_i4
}

