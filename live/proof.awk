# SPDX-License-Identifier: MIT
# Fresh attachment only. One complete observation per worker per signal.
function uint(s) { return s ~ /^(0|[1-9][0-9]*)$/ }
BEGIN { mask[0]=1; for(j=1;j<5;j++) mask[j]=mask[j-1]*2 }
function bit(m,i) { return int(m/mask[i])%2 }
function read_fields(    i,p) {
    for (i=1; i<=NF; ++i) {
        if (split($i,p,"=")!=2) continue
        if (p[1] in field) bad=1
        field[p[1]]=p[2]
    }
}
function required(k) {
    if (!(k in field) || !uint(field[k])) bad=1
    return field[k]+0
}
FILENAME==ARGV[1] {
    if ($1 ~ /^abi=/) {
        ++abi
        read_fields()
        epoch=field["epoch"]
        generation=required("generation")
        if (required("abi")!=2 || !uint(epoch) || epoch+0==0) bad=1
        delete field
    } else if ($1=="signal") {
        ++signals
        read_fields()
        sequence=required("sequence")
        if (("e" field["epoch"])!=("e" epoch)) bad=1
        delete field
    } else if ($1=="telemetry") {
        ++totals
        read_fields()
        if (required("accepted")<1 || required("dispatched")<1 || required("running")<1 ||
            required("deferred_release_fail") || required("deferred_cpu_fail") ||
            required("bad_id") || required("bad_cpu") || required("map_err") ||
            required("signal_invalid") || required("stale_lease")) bad=1
        delete field
    }
    next
}
# Compare requested actions in each signal with the independently written
# v7 CSV. The stream commits a complete consecutive group of four workers.
FILENAME==ARGV[3] {
    cols=split($0,c,",")
    if (FNR==1) {
        if (cols!=121 || c[1]!="tick" || c[13]!="run" || c[14]!="sleep" ||
            c[15]!="migrate" || c[16]!="throttle" || c[17]!="yield") bad=1
        next
    }
    ++csvrows
    if (cols!=121 || !uint(c[1]) || c[1]!=csvrows || c[2]!="orchestra") bad=1
    for (i=0;i<5;i++)
        if (!uint(c[13+i]) || c[13+i]+0!=requests[csvrows-1,i]+0) bad=1
    next
}
$1=="OBS" {
    ++records
    if (NF!=15) bad=1
    for (i=2;i<=15;i++) if (!uint($i)) bad=1
    if (("e" $2)!=("e" epoch) || $3<1 || $4<1 || $5<1 || $5>frames*4 ||
        $6>4 || $11>1 || $12!=0 || $13>19 || $14>4 || ($11==0 && $13!=0) ||
        ($14!=$6 && !($6==1 && $14==0)) || seen[$5]++) bad=1
    for (i=7;i<=10;++i) if ($i>31) bad=1
    if (!($3 in start)) { start[$3]=$4; ++workers }
    if (("t" start[$3])!=("t" $4) || in_frame[int(($5-1)/4),$3]++) bad=1
    if ($15>1 || ($15 && (trial!="adaptive" || !bit($9,2) || !bit($8,2) || !bit($7,2)))) bad=1
    hint_misses+=$15
    ++requests[int(($5-1)/4),$6]
    ++count[$3]
    fallback+=$11
    if ($13==17) ++overrides
    if ($14!=$6) ++changed
    ran=0
    for (i=0; i<5; ++i) {
        if ((bit($10,i) && !bit($9,i)) || (bit($9,i) && !bit($8,i))) bad=1
        if (bit($7,i) && bit($8,i) && bit($9,i) && bit($10,i)) {
            ran=1
            ++action[i]
            if (i==$6 && i==$14) { ++matched; if (i!=0) ++nonrun }
        }
    }
    if (ran) ++effective
    if (ran || $15) { ++executed; ++coverage[$3] }
}
END {
    for (tid in start) {
        if (count[tid]!=frames) bad=1
        if (coverage[tid]>0) ++active
    }
    printf "  Signal %d   generation %d   workers %d/4   kernel ran %d/%d\n",sequence,generation,active,executed,frames*4
    if (hint_misses) printf "  Migration hint missed in %d generations   effective %d/%d\n",hint_misses,effective,frames*4
    printf "  Request matched %d/%d   bridge changed %d\n",matched,frames*4,changed
    printf "  Fallback seen %d   last reason was controller override %d\n",fallback,overrides
    printf "  Observed RUN %d  SLEEP %d  MIGRATE %d  THROTTLE %d  YIELD %d",action[0],action[1],action[2],action[3],action[4]
    if (bad || csvrows!=frames || abi!=1 || signals!=1 || totals!=1 || frames<27 || frames>31 ||
        workers!=4 || active!=4 || sequence!=frames || generation!=frames*4 ||
        records!=generation || executed!=records || !matched) exit 1
    if (!nonrun) exit 2
    if (hint_misses) exit 3
}
