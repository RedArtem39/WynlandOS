# Testing and debugging

## Autotests in QEMU

```bash
make run-gl AUTOTEST=1           # all
make run-gl AUTOTEST=sh          # only the shell and tools
make run-gl AUTOTEST=1 SMP=1     # on one core
```

Test programs run instead of the desktop, and the result is shown in the terminal. A kernel change must pass on 4 cores and on 1.

| Test | What it checks |
|---|---|
| `forktest` | processes, memory, signals |
| `shtest` | tools, Python, Node.js, accounts, packages |
| `sandboxtest` | sandboxes |
| `gltest`, `kmstest` | graphics |
| `sndtest`, `pwtest` | sound |
| `gsttest`, `wpetest` | media and the browser |

## Boot options

They are set at build time; separate several with `\n`:

```bash
make run-gl BOOT_EXTRA='lockdep=1\nstrace=fish'
make live LIVE_EXTRA='lockdep=1'
```

| Option | What it does |
|---|---|
| `strace=NAME` | logs a program's system calls |
| `strace=NAME:fail` | only failed calls that take a path |
| `lockdep=1` | checks the locking order |
| `nvidia=0` | do not load the NVIDIA driver |
| `rge=0` | do not load the RTL8125B driver |
| `netlog=IP:PORT` | sends the kernel log over the network |

## The kernel log

- In QEMU: right in the terminal
- In the system: `dmesg`
- After a crash on real hardware: the `logs` folder on the stick, [more](6-troubleshooting.md#logs)

## GDB

```bash
make debug
# in another terminal
gdb build/kernel.elf -ex 'target remote localhost:1234'
```

## Testing on real hardware

There is no need to write the stick again: tests and kernels come over the network from the developer's computer.

**On the developer's computer**

1. Build an image with your address: `make live NETLOG=IP:5140`
2. Put the test program in `build/devhost`.
3. Add a line to `build/devhost/tests.txt`: number, program, arguments.

   ```
   1 mytest --quick
   ```

4. Run `python3 tools/devhost.py`.

**On the machine being tested**

```bash
test-wyn        # list the tests
test-wyn 1      # run test 1
```

The report and the kernel log appear in `build/netlog`.

> `devhost.py` opens the folder to everyone on the local network without a password. Run it only on your own network.

## A new kernel without writing the stick again

```bash
make devkernel      # on the developer's computer
test-wyn k          # on the machine being tested, then reboot
```

If the new kernel does not boot, press any key in the first 2 seconds at startup: the stick's own kernel is loaded.

## Your own test

A test should exit with 0 on success and print exactly what did not match. Send a test together with a kernel change. Rules: [CONTRIBUTING.md](https://github.com/RedArtem39/WynlandOS/blob/master/CONTRIBUTING.md).
