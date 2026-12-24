# SPDX-License-Identifier: MIT
# Fresh attachment only. One complete observation per worker per signal.
function uint(s) { return s ~ /^(0|[1-9][0-9]*)$/ }
BEGIN { mask[0]=1; for(j=1;j<5;j++) mask[j]=mask[j-1]*2 }
function bit(m,i) { return int(m/mask[i])%2 }
# Surface the first failure on the hardware console before RAM is lost.
function reject(why) { if (!bad) failure=why; bad=1 }
function read_fields(    i,p) {
    for (i=1; i<=NF; ++i) {
        if (split($i,p,"=")!=2) continue
        if (p[1] in field) reject("duplicate status field")
        field[p[1]]=p[2]
    }
}
function required(k) {
    if (!(k in field) || !uint(field[k])) reject("invalid status field " k)
    return field[k]+0
}
function check_counter(k,positive,   value) {
    value=required(k)
    if (positive ? value<1 : value!=0) reject("telemetry " k "=" value)
}
FILENAME==ARGV[1] {
    if ($1 ~ /^abi=/) {
        ++abi
        read_fields()
        epoch=field["epoch"]
        generation=required("generation")
        if (required("abi")!=2 || !uint(epoch) || epoch+0==0) reject("invalid ABI or epoch")
        delete field
    } else if ($1=="signal") {
        ++signals
        read_fields()
        sequence=required("sequence")
        if (("e" field["epoch"])!=("e" epoch)) reject("signal epoch changed")
        delete field
    } else if ($1=="controller_v10") {
        ++controllers
        read_fields()
        controller=field["state"]
        rollbacks=required("rollback")
        if (controller !~ /^(NORMAL|DEGRADED|SATURATED|ROLLBACK|RECOVERY)$/ ||
            !required("generation")) reject("inactive or invalid controller")
        delete field
    } else if ($1=="telemetry") {
        ++totals
        read_fields()
        check_counter("accepted",1)
        check_counter("dispatched",1)
        check_counter("running",1)
        check_counter("deferred_release_fail",0)
        check_counter("deferred_cpu_fail",0)
        check_counter("bad_id",0)
        check_counter("bad_cpu",0)
        check_counter("map_err",0)
        check_counter("signal_invalid",0)
        check_counter("signal_stale",0)
        check_counter("stale_lease",0)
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
            c[15]!="migrate" || c[16]!="throttle" || c[17]!="yield") reject("CSV schema")
        next
    }
    ++csvrows
    if (cols!=121 || !uint(c[1]) || c[1]!=csvrows || c[2]!="orchestra") reject("CSV row " csvrows)
    for (i=0;i<5;i++)
        if (!uint(c[13+i]) || c[13+i]+0!=requests[csvrows-1,i]+0)
            reject("request counts differ at frame " csvrows)
    next
}
$1=="OBS" {
    ++records
    if (NF!=15) reject("truncated observation " records)
    for (i=2;i<=15;i++) if (!uint($i)) reject("invalid observation " records)
    if ($12!=0) reject("execution error at generation " $5)
    if (("e" $2)!=("e" epoch) || $3<1 || $4<1 || $5<1 || $5>frames*4 ||
        $6>4 || $11>1 || $13>19 || $14>4 || ($11==0 && $13!=0) ||
        ($14!=$6 && !($6==1 && $14==0)) || seen[$5]++) reject("invalid record at generation " $5)
    for (i=7;i<=10;++i) if ($i>31) reject("invalid action mask at generation " $5)
    if (!($3 in start)) { start[$3]=$4; ++workers }
    if (("t" start[$3])!=("t" $4) || in_frame[int(($5-1)/4),$3]++)
        reject("worker identity at generation " $5)
    if ($15>1 || ($15 && (trial!="adaptive" || !bit($9,2) || !bit($8,2) || !bit($7,2))))
        reject("migration hint at generation " $5)
    hint_misses+=$15
    ++requests[int(($5-1)/4),$6]
    ++count[$3]
    fallback+=$11
    ++requested[$6]
    if ($13==17) ++overrides
    if ($13==11) ++unstable
    if ($13==4) ++expired
    if ($14!=$6) ++changed
    ran=0
    for (i=0; i<5; ++i) {
        if ((bit($10,i) && !bit($9,i)) || (bit($9,i) && !bit($8,i)))
            reject("callback order at generation " $5)
        if (bit($7,i) && bit($8,i) && bit($9,i) && bit($10,i)) {
            ran=1
            ++action[i]
            if (i==$6 && i==$14) { ++matched; ++exact[i]; if (i!=0) ++nonrun }
        }
    }
    if (ran) ++effective
    if (ran || $15) { ++executed; ++coverage[$3] }
    else reject("no execution at generation " $5)
}
END {
    for (tid in start) {
        if (count[tid]!=frames) reject("missing worker observation")
        if (coverage[tid]>0) ++active
    }
    printf "  Signal %d   generation %d   workers %d/4   kernel ran %d/%d\n",sequence,generation,active,executed,frames*4
    printf "  Controller %s   rollbacks %d\n",controller,rollbacks
    if (hint_misses) printf "  Migration hint missed in %d generations   effective %d/%d\n",hint_misses,effective,frames*4
    printf "  Request matched %d/%d   bridge changed %d\n",matched,frames*4,changed
    printf "  Fallback seen %d   last reason was controller override %d\n",fallback,overrides
    printf "  Last reason unstable %d   expired %d   other %d\n",unstable,expired,fallback-overrides-unstable-expired
    printf "  Matched RUN %d/%d  SLEEP %d/%d  MIGRATE %d/%d  THROTTLE %d/%d  YIELD %d/%d\n",exact[0],requested[0],exact[1],requested[1],exact[2],requested[2],exact[3],requested[3],exact[4],requested[4]
    printf "  Observed RUN %d  SLEEP %d  MIGRATE %d  THROTTLE %d  YIELD %d",action[0],action[1],action[2],action[3],action[4]
    if (csvrows!=frames || abi!=1 || signals!=1 || controllers!=1 || totals!=1 || frames<27 || frames>31 ||
        workers!=4 || active!=4 || sequence!=frames || generation!=frames*4 ||
        records!=generation || executed!=records) reject("incomplete trial totals")
    if (!matched) reject("no requests matched")
    if (bad) {
        printf "\n  Check failed - %s",failure
        exit 1
    }
    if (!nonrun) exit 2
    if (hint_misses) exit 3
    if (unstable || expired) exit 4
    if (controller!="NORMAL" || rollbacks) exit 5
    if (changed || matched!=records) exit 6
}
