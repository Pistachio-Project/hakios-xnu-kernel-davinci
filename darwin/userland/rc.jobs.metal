# iOS 26/27 (RC_JOBS=darwin/userland/rc.jobs.metal root26-darwin.sh; boot-arg metal_procs=metal_test): the Metal plug-in's own
# paths on the phone's GPU, a "metal_test: PASS" or "FAIL" line for each (metal_test.m).
/hakios/bin/rwtouch wait 60
/hakios/bin/metal_test
