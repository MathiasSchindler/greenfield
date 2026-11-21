BEGIN {
    FS = OFS = ","
    header = "family,case,repeat,workers,active_workers,records,bytes_per_record,batch_records,grain,window,work,working_set_bytes,buffer_policy,operations,operation_unit,ns,bytes_copied,peak_live_payload_bytes,retained_payload_bound_bytes,checksum"
    if (repeats != 2 && repeats != 5) fail("specify repeats=2 or repeats=5")
}
function fail(message) {
    print "scenario report: " message > "/dev/stderr"
    bad = 1
    exit 1
}
function number(s) { return s ~ /^[0-9]+$/ }
function optional(s) { return s == "NA" || number(s) }
function median(a, n,    i,j,t) {
    for (i = 2; i <= n; i++) {
        t = a[i]
        for (j = i - 1; j >= 1 && a[j] > t; j--) a[j+1] = a[j]
        a[j+1] = t
    }
    return n % 2 ? a[(n+1)/2] : (a[n/2] + a[n/2+1]) / 2
}
/^#/ { next }
$0 == header {
    if (headers[FILENAME]++) fail("duplicate header in " FILENAME)
    next
}
{
    if (NF != 20 || headers[FILENAME] != 1) fail("invalid header/shape in " FILENAME)
    for (i = 3; i <= 6; i++) if (!number($i)) fail("invalid integer")
    for (i = 8; i <= 11; i++) if (!number($i)) fail("invalid parameter")
    if (!optional($7) || !optional($12) || !number($14) || !number($16) ||
        !number($17) || !optional($18) || !optional($19) || !number($20) ||
        $3 >= repeats || $4 < 1 || $4 > 256 || $5 < 1 || $5 > $4 || $14 < 1)
        fail("invalid measurement in " FILENAME)
    family = $1
    if (family != "pipeline" && family != "scheduling" && family != "allocation")
        fail("unknown family")
    if (file_family[FILENAME] && file_family[FILENAME] != family) fail("mixed families")
    file_family[FILENAME] = family
    if (family == "pipeline") {
        if (($2 != "copy" && $2 != "borrow") || $15 != "records" || $14 != $6 ||
            ($7 != 64 && $7 != 4096 && $7 != 65536) || ($8 != 1 && $8 != 16) ||
            $6 != (repeats == 2 ? ($7 == 65536 ? 32 : 128) : ($7 == 65536 ? 128 : 1024)) ||
            $9 != 0 || $11 != 0 ||
            $10 != 16 || $12 != $6 * $7 || $13 != "preloaded_input" ||
            $17 != ($2 == "copy" ? $6 * $7 : 0) || $18 == "NA" || $19 == "NA" ||
            $18 < $12 || $18 > $19 || ($2 == "borrow" && $18 != $12))
            fail("invalid pipeline accounting")
        semantic = family SUBSEP $6 SUBSEP $7
    } else {
        semantic = family SUBSEP $2 SUBSEP $6 SUBSEP $7 SUBSEP $8 SUBSEP $9 SUBSEP $10 SUBSEP $11
        if (family == "scheduling") {
            if ($2 !~ /^(balanced_long|stragglers|source_bound|sink_bound|short_after_idle)$/ ||
                $15 != "records" || $14 != $6 || $17 != 0 ||
                $6 != ($2 == "short_after_idle" ? 64 : repeats == 2 ? 512 : 8192) ||
                $7 != 16 || $8 != 1 || $9 != 0 || $12 != "NA" ||
                $18 != "NA" || $19 != "NA" ||
                $11 != ($2 == "balanced_long" ? 0 : $2 == "stragglers" ? 1 : $2 == "source_bound" ? 2 : $2 == "sink_bound" ? 3 : 4) ||
                $13 != ($2 == "short_after_idle" ? "idle_2ms_before_call" : "warm_executor") ||
                ($2 == "stragglers" ? ($10 != 0 && $10 != 4) : $10 != 0))
                fail("invalid scheduling case")
        } else if ($2 == "mixed_lifetimes") {
            if ($15 != "heap_calls" || $7 != "NA" || $18 != "NA" || $19 == "NA" ||
                $6 != (repeats == 2 ? 64 : 1024) ||
                $8 != (repeats == 2 ? 16 : 64) || $9 != 1 || $10 != 0 ||
                $11 != (repeats == 2 ? 3 : 16) || $12 != "NA" ||
                $13 != "private_heaps_endpoints_touched" ||
                $17 == 0 || ($6 == 64 ? $14 != 380 : ($6 != 1024 || $14 != 23552)))
                fail("invalid lifetime accounting")
        } else if ($2 == "copy_reused" || $2 == "copy_rotating") {
            if ($15 != "bytes" || $14 != $6 * $7 || $17 != $14 || $5 != 1 ||
                $6 != (repeats == 2 ? 64 : 4096) || $8 != 1 || $9 != 0 || $10 != 0 || $11 != 0 ||
                $7 != 65536 || $18 == "NA" || $19 != $18 ||
                $18 != $6 * $7 || $13 != ($2 == "copy_reused" ? "reused_pair" : "rotating_pairs") ||
                $12 != ($2 == "copy_reused" ? 2 * $7 : $18))
                fail("invalid working-set accounting")
            semantic = family SUBSEP "working_sets" SUBSEP $6 SUBSEP $7
        } else fail("unknown allocation case")
    }
    if (semantic in checksums && checksums[semantic] != "x" $20)
        fail("checksum differs across equivalent cases/processes")
    checksums[semantic] = "x" $20
    key = $1 OFS $2 OFS $4
    for (i = 6; i <= 15; i++) key = key OFS $i
    fk = FILENAME SUBSEP key
    if (seen[fk SUBSEP $3]++) fail("duplicate repeat")
    if (!counts[fk]++) {
        file_groups[FILENAME]++
        file_keys[++nfilekeys] = fk
        config[fk] = key
        files[fk] = FILENAME
    }
    values[fk SUBSEP $3] = $16 + 0
    samples[key]++
    if (!(key in min_active) || $5 < min_active[key]) min_active[key] = $5
    if ($5 > max_active[key]) max_active[key] = $5
    if ($18 != "NA" && (!(key in peaks) || $18 > peaks[key])) peaks[key] = $18
    if ($19 != "NA" && (!(key in bounds) || $19 > bounds[key])) bounds[key] = $19
    operations[key] = $14
}
END {
    if (bad) exit 1
    if (!nfilekeys) fail("no measurements")
    for (f in headers) {
        expected = file_family[f] == "pipeline" ? 12 : file_family[f] == "scheduling" ? 6 : 3
        if (file_groups[f] != expected) fail("incomplete case matrix in " f)
    }
    for (k = 1; k <= nfilekeys; k++) {
        fk = file_keys[k]
        if (counts[fk] != repeats) fail("missing repeats in " files[fk])
        for (i = 1; i <= repeats; i++) sample[i] = values[fk SUBSEP (i-1)]
        key = config[fk]
        processes[key]++
        process_values[key SUBSEP processes[key]] = median(sample, repeats)
    }
    print "family,case,workers,records,bytes_per_record,batch_records,grain,window,work,working_set_bytes,buffer_policy,operations,operation_unit,processes,samples,median_process_ns,min_process_median_ns,max_process_median_ns,median_ns_per_operation,min_active_workers,max_active_workers,max_peak_live_payload_bytes,max_retained_payload_bound_bytes"
    for (key in processes) {
        n = processes[key]
        for (i = 1; i <= n; i++) sample[i] = process_values[key SUBSEP i]
        middle = median(sample, n)
        printf "%s,%d,%d,%.0f,%.0f,%.0f,", key,n,samples[key],middle,sample[1],sample[n]
        if (middle > 0) printf "%.6f,",middle/operations[key]
        else printf "NA,"
        print min_active[key],max_active[key],(key in peaks ? peaks[key] : "NA"),(key in bounds ? bounds[key] : "NA")
    }
}
