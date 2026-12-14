# picoquic stock packet loop against the select loop, strace -f -c, run 49328793824

One 60 s capped transfer at 50 Mbit/s and 50 ms (profile shaped50_rtt50), sender side, pinned. The select loop is the same program built with -DPICOQUIC_USES_SELECT.

## x64, stock loop

    % time     seconds  usecs/call     calls    errors syscall
    ------ ----------- ----------- --------- --------- ----------------
     77.56    5.461765           4   1171304   1160178 recvmmsg
     21.19    1.491986           9    159056           sendmsg
      1.24    0.087412          13      6671           poll
      0.00    0.000288          10        27           brk
      0.00    0.000115           5        23           write
      0.00    0.000096           3        26           getpid
      0.00    0.000066          11         6         1 openat
      0.00    0.000027           1        18           futex
      0.00    0.000018           3         6           close
      0.00    0.000012           2         6           setsockopt

## x64, select loop

    % time     seconds  usecs/call     calls    errors syscall
    ------ ----------- ----------- --------- --------- ----------------
     54.81    1.879631           9    188049           pselect6
     43.07    1.476884           8    167041           sendmsg
      2.10    0.071917           6     11125           recvmmsg
      0.01    0.000202           7        26           brk
      0.00    0.000170           7        23           write
      0.00    0.000116           8        13           mmap
      0.00    0.000081          13         6         1 openat
      0.00    0.000066           2        26           getpid
      0.00    0.000042           7         6           close
      0.00    0.000027           4         6           setsockopt

## arm64, stock loop

    % time     seconds  usecs/call     calls    errors syscall
    ------ ----------- ----------- --------- --------- ----------------
     92.93    5.162766           1   4827873   4815245 recvmmsg
      6.60    0.366843           2    154124           sendmsg
      0.46    0.025555           3      7652           ppoll
      0.00    0.000106           4        26           brk
      0.00    0.000071          11         6         1 openat
      0.00    0.000031           1        22           write
      0.00    0.000026           4         6           mprotect
      0.00    0.000018           1        11           mmap
      0.00    0.000014           0        18           futex
      0.00    0.000013           2         5           munmap

## arm64, select loop

    % time     seconds  usecs/call     calls    errors syscall
    ------ ----------- ----------- --------- --------- ----------------
     51.82    0.385603           1    193522           pselect6
     45.16    0.336087           2    166099           sendmsg
      2.95    0.021965           1     13031           recvmmsg
      0.02    0.000121         121         1           execve
      0.01    0.000097           4        23           write
      0.01    0.000074          12         6         1 openat
      0.01    0.000068           2        25           brk
      0.00    0.000033           3        11           mmap
      0.00    0.000031           5         6           mprotect
      0.00    0.000017           2         6           close
