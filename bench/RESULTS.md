# Measurements

Every JIT optimisation is kept only if it wins here. Machine: Core Ultra 5 250KF Plus, Lion Cove (CPU 0) and Skymont (CPU 2), Windows 11.
Run with `bench\run.cmd <name>`.

## Guest returns (`returns.c`)

Recursive function, 12 code layouts, 25 interleaved rounds, best per layout, TSC ticks per call. Repeated twice with the same outcome.

| Core | Call sites | Table jump | call/ret | call/ret + stack limit |
|---|---|---|---|---|
| Lion Cove | fixed | 4.00 | 3.69 | 3.70 |
| Lion Cove | varying | 15.87 | 11.61 | 11.47 |
| Skymont | fixed | 5.41 | 4.57 | 4.87 |
| Skymont | varying | 18.44 | 14.81 | 14.85 |

Decision: pair guest calls with host `call`/`ret` and check the stack limit.

## Instruction sequences (`latency.c`)

Cycles per step of a dependent chain, relative to a one-cycle chain measured around each sample.

```
                                    Lion C.  Skymont   cycles per step
xor r,r chain (1 cycle)                1.00     1.00
add r,imm chain                        0.18     0.25
lea base+index*s+disp chain            1.97     2.00
mov r,r + xor                          1.00     1.00
store + load same addr chain           0.50     0.50
xor [m],r rmw chain                    6.27     1.00
movups store + load chain              7.32     6.99
flags save, cmc lahf seto pext         8.24     7.98
flags save, 2 setcc + shifts           7.96     6.02
flags restore, pdep add sahf          10.42     7.98
cmovcc chain                           1.00     1.00
shlx chain                             1.00     1.00
shl imm chain                          1.00     1.00
rorx chain                             1.00     1.00
shrd imm chain                         4.04    15.02
imul chain                             3.00     3.99
mulx high chain                        5.45     4.99
div r32                                6.02     4.49
div r64                               10.47     4.49
lock cmpxchg                          20.50    16.04
lock xadd                             20.08    15.03
xchg [m],r                            19.96    15.01
mov [m],r + mfence                    50.06    15.98
mov [m],r + lock or [rsp]             32.32    15.98
popcnt chain                           4.04     2.99
lzcnt chain                            4.03     2.99
movq x,r + movq r,x                    9.64    10.99
gf2p8affineqb chain                    2.99     2.99
pshufb chain                           1.00     1.00
vmovq x,x (zero upper)                 1.00     1.00
vinsertps zero upper                   1.00     1.00
addsd chain                            2.00     2.00
mulsd chain                            3.00     2.99
fma chain                              3.99     3.99
xor chain + cmp [m],0; jne             1.00     1.00
load chain via [r9]                    4.99     4.99
xor r,[m] from state                   1.00     1.00
8 independent xor r,r                  2.35     2.03
```

Decisions: integer guest registers without a host register live in memory (store and reload cost half a cycle); vector registers get host registers first (reload costs seven); no read-modify-write on guest state on Lion Cove; `lock or` or `xchg` instead of `mfence`.

## Guest kernels, native vector code (`bench/guest.c`)

Compiled for arm64 with Xcode's clang `-O2` and run by Quince; "native" is the same file compiled by clang `-O2` for this CPU. Milliseconds, best of 6 interleaved runs of 3 passes each, Core Ultra 5 250KF Plus.

| kernel | native | before | after |
|--------|-------:|-------:|------:|
| calls  | 27.7 | 30.1 | 30.4 |
| sieve  | 34.1 | 109.7 | 30.6 |
| hash   | 58.3 | 68.5 | 69.1 |
| sort   | 46.9 | 53.9 | 54.3 |
| trees  | 40.5 | 32.8 | 33.6 |
| matrix | 15.6 | 27.9 | 24.9 |
| bodies | 13.8 | 507.8 | 43.9 |
| text   | 20.0 | 3022.5 | 34.6 |

"After" adds native code for across-lane, by-element, widening, pairwise, permute, conversion, AES, SHA-256 and structure load/store instructions, drops the NaN check after every floating-point operation (the invalid-operation exception is unmasked instead, so only an operation that creates a NaN goes to the interpreter), and tracks which registers already have a clear upper lane across loops.

## Clearing the upper lane inside a dependency chain (`bench/latency.c`)

Cycles per step.

| chain | Lion Cove | Skymont |
|-------|----------:|--------:|
| addsd | 2.00 | 2.00 |
| addsd + vmovq (or vmovsd, vblendpd, vandpd) | 3.99 | 6.99 |
| vfmadd231sd | 3.99 | 3.99 |
| vfmadd231sd + vmovq | 6.98 | 7.98 |
| vmovaps + vfmadd213sd + vmovaps | 3.99 | 3.99 |

Clearing costs a multiple of its own latency because it breaks the fast FP-to-FP forwarding, so the translator proves the lane is clear instead of clearing it.

## Instructions iOS runs most (`bench/hot.c`)

Counted while booting the iOS 27.3 simulator: these were the instructions most often left to the interpreter (1.27 billion in one boot). Nanoseconds per loop, best of 6, two alternating runs of each build.

| loop | before | after |
|------|-------:|------:|
| ldxr/stxr | 20.3 | 14.9 |
| casp | 15.3 | 11.4 |
| cntvct | 18.9 | 8.4 |
| fcvtl/fcvtn | 50.6 | 2.0 |
| sqrdmulh/sqxtun/uqadd | 40.7 | 1.5 |

The clock is now `rdtsc` scaled by the rate CPUID reports: 56 cycles a read, against 97 for `QueryPerformanceCounter`.

## Sharing translated library code between processes

Measured with Xcode running an app in the simulator.

| | before | after |
|---|-------:|------:|
| processes | 335 | 312 |
| committed memory | 35.4 GB | 14.5–16.4 GB |
| idle process | 24 MB | 5 MB |

Code translated from the macOS and iOS library caches now lives in one file per cache that every process maps and that survives restarts. Library caches and translation tables are mapped when first touched, because each mapped gigabyte costs 2 MB of page tables in every process.
