# SPDX-License-Identifier: MIT
# Strict checks for this menu's 4-worker, 100 ms, three-second v7 trace.
BEGIN { FS="," }
function uint(s) { return s ~ /^(0|[1-9][0-9]*)$/ }
NR == 1 {
    if (NF!=121 || $1!="tick" || $2!="mode" || $13!="run" || $14!="sleep" ||
        $15!="migrate" || $16!="throttle" || $17!="yield" ||
        $18!="eligible_workers" || $19!="fallback_workers" ||
        $39!="rejected_frames" || $40!="missed_deadlines" ||
        $41!="metrics_schema" || $46!="action_attempt_count" ||
        $47!="effective_action_success_count" || $48!="action_error_count" ||
        $79!="current_directive_valid") bad=1
    next
}
{
    if (NF!=121 || !uint($1) || $1!=NR-1 || $2!=mode ||
        $41!="orchestra.paper_cpu.metrics/v7" || $79 !~ /^1$/) bad=1
    for (i=13; i<=19; ++i) if (!uint($i) || $i>4) bad=1
    for (i=46; i<=48; ++i) if (!uint($i) || $i>4) bad=1
    if ($13+$14+$15+$16+$17!=4 || $18!=4 || $19!=0 ||
        !uint($39) || !uint($40) || $40+0<missed || $47+$48>$46) bad=1
    rejected+=$39; missed=$40+0; errors+=$48; attempts+=$46; success+=$47
}
END {
    n=NR-1
    printf "frames %d   rejected %d   missed %d   errors %d   acks %d/%d",n,rejected,missed,errors,attempts,n*4
    if (bad || rejected || errors || n<27 || n>31 || n+missed<29 ||
        n+missed>31 || missed>3 || attempts<n*3.6 || (!kernel && success<n*3.6)) exit 1
    if (missed || n!=30 || attempts!=4*n || (!kernel && success!=attempts)) exit 2
}
