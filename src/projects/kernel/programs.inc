/* Name, build rule (special/tool/net), launch roles and privileges. */
program init,       special, IMAGE_INITIAL
program shell,      special, IMAGE_INIT_CHILD
program probe,      special, IMAGE_NO_ARGS | IMAGE_AP
program netprobe,   special, IMAGE_NET
program shutdown,   special, IMAGE_NO_ARGS | IMAGE_SHUTDOWN
#ifdef GREENFIELD_GND
program gnd,        special, IMAGE_NET | IMAGE_BLOCK | IMAGE_BACKGROUND | IMAGE_QUERY_OWNER
program gndworker,  special, IMAGE_QUERY_WORKER
#else
program docs,       special, IMAGE_NET | IMAGE_BACKGROUND
#endif
program ls,         tool,    IMAGE_AP
program echo,       tool,    IMAGE_AP
program cat,        tool,    IMAGE_AP
program touch,      tool,    IMAGE_AP
program rm,         tool,    IMAGE_AP
program lspci,      tool,    0
program lsusb,      tool,    0
program meminfo,    tool,    0
program cpuinfo,    tool,    0
program cpuburn,    tool,    IMAGE_BACKGROUND
program dhcp,       net,     IMAGE_NET | IMAGE_NET_CONFIG
program dig,        net,     IMAGE_NET
program ping,       net,     IMAGE_NET
program traceroute, net,     IMAGE_NET
program netcat,     net,     IMAGE_NET
program memprobe,   special, 0
#ifndef GREENFIELD_GND
program queryprobe, special, IMAGE_QUERY_OWNER
program queryworker,special, IMAGE_QUERY_WORKER
#endif
