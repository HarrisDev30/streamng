/* Jailbreak and payload markers for the bug report: {label, kind, what}.
 * kind: 'p' a running process whose name contains `what` (any case), 'f' a
 * file or folder that exists, 'd' an entry in /data whose name starts with
 * `what`. Taken from each project's source (2026-12). No ports: several are
 * payload loaders, and the report never connects to them. BD-JB, Lua and
 * WebKit entry points leave nothing to see, so the report asks. */
/* Entry points: they run inside another app, so files are the sign. */
{"Y2JB (YouTube app jailbreak)", 'f', "/user/download/PPSA01650/download0.dat"},
{"Y2JB (YouTube app jailbreak)", 'f', "/user/download/PPSA01651/download0.dat"},
{"Y2JB (YouTube app jailbreak)", 'f', "/user/download/PPSA01652/download0.dat"},
/* itsPLK/ps5-unified-autoloader and ps5-bdjb-autoloader: /data/ps5_autoloader[_<title>|_bdjb] */
{"ps5 autoloader (itsPLK)", 'd', "ps5_autoloader"},
{"ps5 autoloader on USB (itsPLK)", 'f', "/mnt/usb0/ps5_autoloader"},
{"Payload Manager (itsPLK)", 'p', "pldmgr"},
{"Payload Manager (itsPLK)", 'f', "/data/pldmgr"},
{"WebKit Autoloader installer (itsPLK)", 'p', "wkali"},
/* HENs and kernel helpers */
{"etaHEN", 'p', "etaHEN"},
{"etaHEN", 'f', "/data/etaHEN"},
{"OnionHEN", 'p', "onion_"}, /* onion_daemon.elf, onion_util.elf, onion_elfldr.elf (seen on a console) */
{"OnionHEN", 'f', "/data/OnionHEN"},
{"OnionHEN", 'f', "/user/data/OnionHEN"},
{"kstuff (kstuff-ng / kstuff-lite)", 'p', "kstuff"},
{"kstuff-lite", 'f', "/data/.kstuff_noautomount"},
{"PS5Debug (etaHEN)", 'p', "PS5Debug"},
/* Loaders and servers (ps5-payload-dev) */
{"elfldr (payload loader)", 'p', "elfldr"},
{"a payload that didn't name itself", 'p', "payload.elf"},
{"ftpsrv", 'p', "ftpsrv"},
{"shsrv", 'p', "shsrv"},
{"websrv", 'p', "websrv"},
{"klogsrv", 'p', "klogsrv"},
{"gdbsrv", 'p', "gdbsrv"},
/* Others */
{"NineS", 'p', "injector.elf"},
{"ps5-app-dumper", 'p', "ps5-app-dumper"},
{"Itemzflow", 'f', "/user/app/ITEM00001"},
{"Itemzflow daemon", 'f', "/data/itemzflow_daemon"},
