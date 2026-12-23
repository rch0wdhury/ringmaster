# Test runs of version 0.7.0

Each log is the output of `scripts/run_tests.sh`. Twelve runs make up the
suite; a run that needs poll queues is skipped where there are none.

| Log | Where | Result |
| --- | --- | --- |
| `nvme-machine1-linux-7.0.log` | Bare metal, Samsung PM983 NVMe, poll queues | 12 pass |
| `nvme-machine2-linux-7.0.log` | Bare metal, Solidigm D7-P5520 NVMe, poll queues | 12 pass |
| `qemu-linux-7.3-emulated-nvme.log` | QEMU, Linux 7.3.10: an emulated NVMe drive with poll queues, then a virtio disk without; then 27 benchmark variants, all exit 0 | 12 pass; 8 pass, 4 skipped |
| `native-linux-6.18.log` | A cloud VM, virtio disk, no poll queues | 8 pass, 4 skipped |
| `native-linux-6.18-asan-ubsan.log` | The same, built with AddressSanitizer and UndefinedBehaviorSanitizer; no reports | 8 pass, 4 skipped |
| `liburing-versions.txt` | liburing 2.1 to 2.15 | builds and passes from 2.3 |
