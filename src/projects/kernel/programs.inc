/* Name, build rule, launch flags, and shell usage. */
PROGRAM(init,       special, IMAGE_INITIAL, "")
PROGRAM(shell,      special, IMAGE_INIT_CHILD, "")
PROGRAM(probe,      special, IMAGE_AP, "probe [-v] [--quick] | probe fault\nExample: probe --quick -v")
PROGRAM(netprobe,   special, IMAGE_NET, "netprobe [hold|fault] (network test fixture)")
#ifdef GREENFIELD_MINECRAFT
PROGRAM(minecraft,  special, IMAGE_NET | IMAGE_BACKGROUND, "minecraft [--motd TEXT] [--offline-world [--players 1-4]] [&]")
#endif
PROGRAM(shutdown,   special, IMAGE_NO_ARGS | IMAGE_SHUTDOWN, "shutdown (power off a virtual guest)")
PROGRAM(reboot,     tool,    IMAGE_NO_ARGS | IMAGE_SHUTDOWN, "reboot (request a platform reset)")
#ifdef GREENFIELD_SSH
PROGRAM(sshd,       special, IMAGE_NET | IMAGE_SSH_SERVER, "sshd [PORT] (key-only remote diagnostic shell, default port 2222)")
#endif
#ifdef GREENFIELD_GND
PROGRAM(gnd,        special, IMAGE_NET | IMAGE_BLOCK | IMAGE_BACKGROUND, "gnd [PORT [--ram] [--ap|--loops=N] [--no-cache] [--bench-search]] [&]")
#else
#ifdef GREENFIELD_DOCS_TLS
PROGRAM(docs,       special, IMAGE_NET | IMAGE_BACKGROUND | IMAGE_BLOCK, "docs [PORT] [--tls] [&] (serve the built-in documentation)")
#elif defined(GREENFIELD_DOCS_NVME)
PROGRAM(docs,       special, IMAGE_NET | IMAGE_BACKGROUND | IMAGE_BLOCK, "docs [PORT] [&] (requires a formatted journal disk)")
#else
PROGRAM(docs,       special, IMAGE_NET | IMAGE_BACKGROUND, "docs [&] (serve the built-in documentation)")
#endif
#endif
PROGRAM(ls,         tool,    IMAGE_AP | IMAGE_REMOTE, "ls [-l] (-l shows byte counts)")
PROGRAM(echo,       tool,    IMAGE_AP | IMAGE_REMOTE, "echo [TEXT ...]")
PROGRAM(cat,        tool,    IMAGE_AP | IMAGE_REMOTE, "cat [-n] FILE ... (-n numbers lines)")
PROGRAM(touch,      tool,    IMAGE_AP, "touch FILE ... (create empty RAM files)")
PROGRAM(rm,         tool,    IMAGE_INPUT, "rm [-i] FILE ... (-i confirms each removal)")
PROGRAM(cp,         tool,    IMAGE_AP, "cp SRC DST (copy or replace a RAM file)")
PROGRAM(edit,       tool,    IMAGE_INPUT, "edit FILE (enter text, then .save or .quit)\nExample: edit note")
PROGRAM(lspci,      tool,    IMAGE_REMOTE, "lspci (show PCI functions and claimed drivers)")
PROGRAM(rtl8168,    tool,    IMAGE_RTL8168_TEST, "rtl8168 [test|load] (Realtek diagnostics; packet tests in the experimental UEFI build)")
PROGRAM(lsusb,      tool,    IMAGE_REMOTE, "lsusb (show the configured USB boot keyboard)")
PROGRAM(meminfo,    tool,    IMAGE_REMOTE, "meminfo (show memory tracked by Greenfield)")
PROGRAM(cpuinfo,    tool,    IMAGE_REMOTE, "cpuinfo (show CPU identity and topology)")
PROGRAM(ps,         tool,    IMAGE_REMOTE, "ps [PID] (show process state and memory)")
PROGRAM(top,        tool,    0, "top [SAMPLES [INTERVAL_MS]] (sample scheduler activity)")
PROGRAM(cpuburn,    tool,    IMAGE_BACKGROUND, "cpuburn [MS] [&]")
PROGRAM(schedbench, tool,    IMAGE_BACKGROUND | IMAGE_SCHED_BENCH, "schedbench part ITER SEED & | schedbench fg ITER SEED | schedbench result JOB")
PROGRAM(dhcp,       net,     IMAGE_NET | IMAGE_NET_CONFIG, "dhcp [show|renew|static ADDRESS MASK GATEWAY DNS]")
PROGRAM(dig,        net,     IMAGE_NET, "dig NAME (IPv4 DNS lookup)")
PROGRAM(ping,       net,     IMAGE_NET, "ping HOST [COUNT (1..8)]")
PROGRAM(traceroute, net,     IMAGE_NET, "traceroute HOST [HOPS (1..16)]")
PROGRAM(netcat,     net,     IMAGE_NET, "netcat HOST PORT [TEXT]")
PROGRAM(curl,       net,     IMAGE_NET, "curl [-I] http://HOST[:PORT][/PATH] (fetch body or headers)")
PROGRAM(httpcheck,  net,     IMAGE_NET, "httpcheck [PORT] (serve one plain-text HTTP response, default port 8080)")
PROGRAM(tcpcheck,   net,     IMAGE_NET, "tcpcheck HOST PORT (test and time a TCP connection)")
PROGRAM(netinfo,    tool,    IMAGE_NET | IMAGE_REMOTE, "netinfo (show network driver, link, IPv4 configuration and counters)")
PROGRAM(nettraffic, net,     IMAGE_NET | IMAGE_BACKGROUND, "nettraffic [SECONDS (1..60)] [&] (count Ethernet traffic by direction and type)")
PROGRAM(netbench,   net,     IMAGE_NET | IMAGE_BACKGROUND, "netbench HOST [COUNT [ICMP_BYTES]] [&] (measure ICMP round trips and loss)")
PROGRAM(memprobe,   special, 0, "memprobe (check high-memory availability)")
#ifdef GREENFIELD_BLOCK_TEST
PROGRAM(blockprobe, special, IMAGE_BLOCK, "blockprobe write|verify|readonly|detach|leased (test disposable block media)")
#endif
#ifdef GREENFIELD_SMP_TEST
PROGRAM(bench_parallel, special, 0, "bench_parallel [--quick]")
PROGRAM(bench_stream, special, 0, "bench_stream [--quick]")
PROGRAM(smpprobe, special, 0, "smpprobe [fault|guard|futex|preempt|teardown|stress [fault]]")
#endif
#ifndef GREENFIELD_GND
PROGRAM(queryprobe, special, IMAGE_QUERY_OWNER, "queryprobe (exercise query workers)")
PROGRAM(queryworker,special, IMAGE_QUERY_WORKER, "")
#endif
