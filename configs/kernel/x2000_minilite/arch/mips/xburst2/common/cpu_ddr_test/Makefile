# Build only the DDR bandwidth monitor (/sys/kernel/debug/ddr/monitors) when
# CONFIG_XBURST2_CPU_TEST is enabled; omit unported/intrusive stress tests.
obj-y += ddr_bandwidth_monitor.o
ccflags-y += -Wno-unused-function
