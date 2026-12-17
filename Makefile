HOST_CC ?= cc
GO ?= go
CROSS_COMPILE ?= arm-linux-gnueabi-
TARGET_CC := $(CROSS_COMPILE)gcc
TARGET_STRIP := $(CROSS_COMPILE)strip

GEN_DIR := build/generated
GEN_VERSION := $(GEN_DIR)/version.h

SRC_DIR := src
CARRIER_DIR := $(SRC_DIR)/carrier
TRANSPORT_DIR := $(SRC_DIR)/transport
RUNTIME_DIR := $(SRC_DIR)/runtime
SERVICES_DIR := $(SRC_DIR)/services
HOST_SUBSYS_DIR := $(SRC_DIR)/host
ZEROMUX_DIR := $(HOST_SUBSYS_DIR)/zeromux
SUPERVISOR_DIR := $(SRC_DIR)/supervisor
LINK_DIR := $(SRC_DIR)/link
UNIT_TEST_DIR := tests/unit
INTEGRATION_TEST_DIR := tests/integration

COMMON_CFLAGS := -std=c11 -D_GNU_SOURCE -Wall -Wextra -I$(GEN_DIR) -I$(SRC_DIR) -I$(CARRIER_DIR) -I$(TRANSPORT_DIR) -I$(RUNTIME_DIR) -I$(SERVICES_DIR) -I$(HOST_SUBSYS_DIR) -I$(ZEROMUX_DIR) -I$(SUPERVISOR_DIR) -I$(LINK_DIR)
HOST_CFLAGS ?= -O2
TARGET_CFLAGS ?= -Os -march=armv5te -marm -mfloat-abi=soft
TARGET_LDFLAGS := -static

HOST_DIR := build/host
TARGET_DIR := build/target
GO_CACHE := $(abspath $(HOST_DIR)/go-cache)

LMUX := $(SRC_DIR)/lmux.c
LXF_SRC := $(SRC_DIR)/lxf.c
LXF_HDR := $(SRC_DIR)/lxf.h
LMUXD := $(RUNTIME_DIR)/lmuxd.c
COMMON_SRC := $(TRANSPORT_DIR)/protocol.c $(LXF_SRC)
LMUX2_SRC := $(TRANSPORT_DIR)/lmux2_protocol.c $(TRANSPORT_DIR)/lmux2_core.c $(TRANSPORT_DIR)/lmux2_control.c
CARRIER_SRC := $(CARRIER_DIR)/carrier.c $(CARRIER_DIR)/carrier_tty.c $(CARRIER_DIR)/carrier_fd.c $(CARRIER_DIR)/carrier_unix.c $(CARRIER_DIR)/carrier_dispatch.c $(CARRIER_DIR)/dispatch_ipc.c $(CARRIER_DIR)/carrier_manager.c $(CARRIER_DIR)/lmc1.c $(CARRIER_DIR)/dirty.c
DISPATCHER_SRC := $(RUNTIME_DIR)/lmux_uart_dispatch.c $(CARRIER_DIR)/dispatcher.c $(CARRIER_DIR)/dispatch_ipc.c $(CARRIER_DIR)/dirty.c $(TRANSPORT_DIR)/protocol.c $(LINK_DIR)/link_protocol.c
SERVICES_SRC := $(SERVICES_DIR)/services.c $(SERVICES_DIR)/service_pty.c $(SERVICES_DIR)/service_unix.c $(SERVICES_DIR)/service_file.c $(SERVICES_DIR)/service_exec.c
HOST_SUBSYS_SRC := $(HOST_SUBSYS_DIR)/host_services.c $(HOST_SUBSYS_DIR)/host_endpoints.c $(HOST_SUBSYS_DIR)/host_control.c $(HOST_SUBSYS_DIR)/host_control_structured.c $(HOST_SUBSYS_DIR)/host_operator.c $(HOST_SUBSYS_DIR)/host_admin.c $(HOST_SUBSYS_DIR)/host_link.c
ZEROMUX_SRC := $(ZEROMUX_DIR)/zeromux.c $(ZEROMUX_DIR)/session.c $(ZEROMUX_DIR)/probe.c $(ZEROMUX_DIR)/sender.c $(ZEROMUX_DIR)/sender_uudecode.c $(ZEROMUX_DIR)/install.c
SUPERVISOR_SRC := $(SUPERVISOR_DIR)/supervisor.c $(SUPERVISOR_DIR)/supervisor_worker.c $(SUPERVISOR_DIR)/supervisor_proxy.c $(SUPERVISOR_DIR)/supervisor_link.c $(SUPERVISOR_DIR)/supervisor_storage.c
LINK_SRC := $(LINK_DIR)/link_protocol.c $(LINK_DIR)/link_endpoint.c $(LINK_DIR)/boot_protocol.c
LMUX2_RUNTIME_SRC := $(RUNTIME_DIR)/lmux2_runtime.c
CARRIER_HDRS := $(CARRIER_DIR)/carrier.h $(CARRIER_DIR)/carrier_manager.h $(CARRIER_DIR)/lmc1.h $(CARRIER_DIR)/dirty.h $(CARRIER_DIR)/dispatch_ipc.h $(CARRIER_DIR)/dispatcher.h
TRANSPORT_HDRS := $(TRANSPORT_DIR)/lmux.h $(TRANSPORT_DIR)/lmux2_protocol.h $(TRANSPORT_DIR)/lmux2_core.h $(TRANSPORT_DIR)/lmux2_control.h $(TRANSPORT_DIR)/lmux2_service.h
SERVICES_HDRS := $(SERVICES_DIR)/services.h
HOST_SUBSYS_HDRS := $(HOST_SUBSYS_DIR)/host.h $(HOST_SUBSYS_DIR)/host_control_structured.h
ZEROMUX_HDRS := $(ZEROMUX_DIR)/zeromux.h $(ZEROMUX_DIR)/session.h $(ZEROMUX_DIR)/probe.h $(ZEROMUX_DIR)/sender.h $(ZEROMUX_DIR)/install.h
SUPERVISOR_HDRS := $(SUPERVISOR_DIR)/supervisor.h
LINK_HDRS := $(LINK_DIR)/link_protocol.h $(LINK_DIR)/link_endpoint.h $(LINK_DIR)/boot_protocol.h
RUNTIME_HDRS := $(RUNTIME_DIR)/lmux2_runtime.h
TEST_PROTOCOL := $(UNIT_TEST_DIR)/test_protocol.c
TEST_LMUX2 := $(UNIT_TEST_DIR)/test_lmux2.c
TEST_LMUX_CLIENT := $(UNIT_TEST_DIR)/test_lmux_client.c
TEST_CARRIER := $(UNIT_TEST_DIR)/test_carrier.c
TEST_DIRTY := $(UNIT_TEST_DIR)/test_dirty.c
TEST_DISPATCHER := $(UNIT_TEST_DIR)/test_dispatcher.c
TEST_SUPERVISOR := $(UNIT_TEST_DIR)/test_supervisor.c
TEST_LINK := $(UNIT_TEST_DIR)/test_link.c
TEST_ZEROMUX := $(UNIT_TEST_DIR)/test_zeromux.c
TEST_LMUX2_INTEGRATION := $(INTEGRATION_TEST_DIR)/test_lmux2_integration.c
TEST_LMUX2_PTY_INTEGRATION := $(INTEGRATION_TEST_DIR)/test_lmux2_pty_integration.c
TEST_LMUX2_FILE_INTEGRATION := $(INTEGRATION_TEST_DIR)/test_lmux2_file_integration.c
TEST_SUPERVISOR_INTEGRATION := $(INTEGRATION_TEST_DIR)/test_supervisor_integration.c
TEST_DIRTY_INTEGRATION := $(INTEGRATION_TEST_DIR)/test_dirty_integration.c
TEST_DISPATCHER_INTEGRATION := $(INTEGRATION_TEST_DIR)/test_dispatcher_integration.c
GO_SRC := go.mod $(shell find cmd internal -name '*.go' 2>/dev/null)
VERSION_INPUTS := VERSION Makefile $(LMUX) $(LMUXD) $(DISPATCHER_SRC) $(TRANSPORT_HDRS) $(CARRIER_HDRS) $(SERVICES_HDRS) $(HOST_SUBSYS_HDRS) $(ZEROMUX_HDRS) $(SUPERVISOR_HDRS) $(LINK_HDRS) $(LXF_SRC) $(LXF_HDR) $(COMMON_SRC) $(LMUX2_SRC) $(CARRIER_SRC) $(SERVICES_SRC) $(HOST_SUBSYS_SRC) $(ZEROMUX_SRC) $(SUPERVISOR_SRC) $(LINK_SRC) $(LMUX2_RUNTIME_SRC) $(RUNTIME_HDRS) $(TEST_PROTOCOL) $(TEST_LMUX2) $(TEST_CARRIER) $(TEST_DIRTY) $(TEST_DISPATCHER) $(TEST_SUPERVISOR) $(TEST_LINK) $(TEST_ZEROMUX) $(TEST_LMUX2_INTEGRATION) $(TEST_LMUX2_PTY_INTEGRATION) $(TEST_LMUX2_FILE_INTEGRATION) $(TEST_SUPERVISOR_INTEGRATION) $(TEST_DIRTY_INTEGRATION) $(TEST_DISPATCHER_INTEGRATION) $(TEST_LMUX_CLIENT)

UNIT_TEST_BINS := $(HOST_DIR)/test_protocol $(HOST_DIR)/test_lmux2 $(HOST_DIR)/test_carrier $(HOST_DIR)/test_dirty $(HOST_DIR)/test_dispatcher $(HOST_DIR)/test_supervisor $(HOST_DIR)/test_link $(HOST_DIR)/test_zeromux $(HOST_DIR)/test_lmux_client
UNIT_TEST_BINS += $(HOST_DIR)/test_host_scheduler
PROCESS_TEST_BINS := $(HOST_DIR)/test_lmux2_integration $(HOST_DIR)/test_lmux2_pty_integration $(HOST_DIR)/test_lmux2_file_integration $(HOST_DIR)/test_supervisor_integration $(HOST_DIR)/test_dirty_integration $(HOST_DIR)/test_dispatcher_integration
CARRIER_PROCESS_DEPS := $(HOST_DIR)/lmuxd $(HOST_DIR)/lmux $(HOST_DIR)/test_supervisor_integration $(HOST_DIR)/test_dirty_integration

SOAK_RUNS ?= 1
CARRIER_SOAK_RUNS ?= 5

.PHONY: all host target strip-target clean selftest new-build bump-version go-test test-unit test-dirty test-dispatcher test-carrier test-carrier-switch test-structured-dirty test-carrier-soak test-usb-regression test-lifecycle test-services test-hc2-peercred test-soak verify-release

all: host target

host: $(HOST_DIR)/lmuxd $(HOST_DIR)/lmux $(HOST_DIR)/lmux-uart-dispatch $(HOST_DIR)/lmux-mcp $(HOST_DIR)/lmuxd-operator-test $(UNIT_TEST_BINS) $(PROCESS_TEST_BINS)

target: $(TARGET_DIR)/lmuxd $(TARGET_DIR)/lmux $(TARGET_DIR)/lmux-uart-dispatch $(TARGET_DIR)/test_lmux2

test-unit: $(UNIT_TEST_BINS) go-test
	$(HOST_DIR)/test_protocol
	$(HOST_DIR)/test_lmux2
	$(HOST_DIR)/test_carrier
	$(HOST_DIR)/test_dirty
	$(HOST_DIR)/test_dispatcher
	$(HOST_DIR)/test_supervisor
	$(HOST_DIR)/test_link
	$(HOST_DIR)/test_zeromux
	$(HOST_DIR)/test_lmux_client
	$(HOST_DIR)/test_host_scheduler

test-dirty: $(HOST_DIR)/test_dirty $(HOST_DIR)/test_dirty_integration
	$(HOST_DIR)/test_dirty
	$(HOST_DIR)/test_dirty_integration

test-dispatcher: $(HOST_DIR)/lmuxd $(HOST_DIR)/lmux $(HOST_DIR)/lmux-uart-dispatch $(HOST_DIR)/test_dispatcher $(HOST_DIR)/test_dispatcher_integration $(HOST_DIR)/test_supervisor_integration
	$(HOST_DIR)/test_dispatcher
	$(HOST_DIR)/test_dispatcher_integration
	env LMUX_SUP_IT_ONLY_DISPATCHER=1 $(HOST_DIR)/test_supervisor_integration

test-carrier: $(HOST_DIR)/test_carrier $(HOST_DIR)/test_dirty $(HOST_DIR)/test_dispatcher $(HOST_DIR)/test_dispatcher_integration $(CARRIER_PROCESS_DEPS)
	$(HOST_DIR)/test_carrier
	$(HOST_DIR)/test_dirty
	$(HOST_DIR)/test_dispatcher
	$(HOST_DIR)/test_dispatcher_integration
	env LMUX_SUP_IT_ONLY_DISPATCHER=1 $(HOST_DIR)/test_supervisor_integration
	$(HOST_DIR)/test_dirty_integration
	env LMUX_SUP_IT_ONLY_CARRIER_B1=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_CARRIER_B2=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_CARRIER_B4=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_STRUCTURED_DIRTY=1 $(HOST_DIR)/test_supervisor_integration

test-carrier-switch: $(CARRIER_PROCESS_DEPS)
	env LMUX_SUP_IT_ONLY_CARRIER_B2=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_CARRIER_B4=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_STRUCTURED_DIRTY=1 $(HOST_DIR)/test_supervisor_integration

test-structured-dirty: $(CARRIER_PROCESS_DEPS)
	env LMUX_SUP_IT_ONLY_STRUCTURED_DIRTY=1 $(HOST_DIR)/test_supervisor_integration

test-usb-regression: $(CARRIER_PROCESS_DEPS)
	env LMUX_SUP_IT_ONLY_USB_REGRESSION=1 $(HOST_DIR)/test_supervisor_integration

test-carrier-soak: $(CARRIER_PROCESS_DEPS)
	@test "$(CARRIER_SOAK_RUNS)" -ge 1 2>/dev/null || { echo "CARRIER_SOAK_RUNS must be a positive integer" >&2; exit 2; }
	@set -eu; i=1; while [ $$i -le "$(CARRIER_SOAK_RUNS)" ]; do \
		echo "carrier switch soak $$i/$(CARRIER_SOAK_RUNS)"; \
		$(HOST_DIR)/test_dirty_integration; \
		env LMUX_SUP_IT_ONLY_CARRIER_B2=1 $(HOST_DIR)/test_supervisor_integration; \
		env LMUX_SUP_IT_ONLY_CARRIER_B4=1 $(HOST_DIR)/test_supervisor_integration; \
		i=$$((i + 1)); \
	done

test-lifecycle: $(HOST_DIR)/test_supervisor $(CARRIER_PROCESS_DEPS)
	$(HOST_DIR)/test_supervisor
	env LMUX_SUP_IT_ONLY_OUTER_FIRST_CONTACT_LOST_HELLO=1 LMUX_SUP_IT_OUTER_FIRST_CONTACT_TARGET_FIRST=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_OUTER_FIRST_CONTACT_LOST_HELLO=1 LMUX_SUP_IT_OUTER_FIRST_CONTACT_TARGET_FIRST=0 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_OUTER_FIRST_CONTACT_LOST_ACK=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_OUTER_FAULT_SEQ_H2T=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_STRUCTURED_RECONNECT=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_STRUCTURED_WORKER=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_STRUCTURED_DEPLOY=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_INSTALL_RESTART_SHORTCUT=1 $(HOST_DIR)/test_supervisor_integration

test-services: $(HOST_DIR)/lmuxd $(HOST_DIR)/lmux $(HOST_DIR)/lmux-mcp $(PROCESS_TEST_BINS) $(HOST_DIR)/test_lmux_client
	$(HOST_DIR)/test_lmux_client
	env LMUX_SUP_IT_ONLY_STREAM_BASIC=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_STREAM_CLEANUP=1 $(HOST_DIR)/test_supervisor_integration
	$(HOST_DIR)/test_lmux2_integration
	$(HOST_DIR)/test_lmux2_pty_integration
	$(HOST_DIR)/test_lmux2_file_integration
	env LMUX_SUP_IT_ONLY_RPC_UNIX=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_PRIVATE_EXEC=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_STRUCTURED_CONTROL=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_HC2_TRANSPORT=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_HC2_MULTI=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_HC2_SESSIONS=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_HC2_RECOVERY=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_HC2_FAIRNESS=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_HC2_OPERATOR=1 $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_FILE_GET_IDENTITY=1 $(HOST_DIR)/test_supervisor_integration
	GOCACHE=$(GO_CACHE) $(GO) test ./internal/debug ./internal/gdbmi ./internal/hc2 ./internal/mcpapp
	LMUX_MCP_IT=1 GOCACHE=$(GO_CACHE) $(GO) test ./cmd/lmux-mcp

$(HOST_DIR)/test_host_scheduler: $(UNIT_TEST_DIR)/test_host_scheduler.c $(COMMON_SRC) $(LMUX2_SRC) $(CARRIER_SRC) $(SERVICES_SRC) $(HOST_SUBSYS_SRC) $(SUPERVISOR_SRC) $(LINK_SRC) $(LMUX2_RUNTIME_SRC) $(HOST_SUBSYS_HDRS) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(UNIT_TEST_DIR)/test_host_scheduler.c $(COMMON_SRC) $(LMUX2_SRC) $(CARRIER_SRC) $(SERVICES_SRC) $(HOST_SUBSYS_SRC) $(SUPERVISOR_SRC) $(LINK_SRC)

$(HOST_DIR)/lmuxd-operator-test: $(INTEGRATION_TEST_DIR)/host_operator_test_driver.c $(COMMON_SRC) $(LMUX2_SRC) $(CARRIER_SRC) $(SERVICES_SRC) $(HOST_SUBSYS_SRC) $(SUPERVISOR_SRC) $(LINK_SRC) $(LMUX2_RUNTIME_SRC) $(HOST_SUBSYS_HDRS) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -Wl,--wrap=v2_runtime_stream_write,--wrap=v2_runtime_stream_read,--wrap=v2_runtime_stream_state,--wrap=fchown -o $@ $(INTEGRATION_TEST_DIR)/host_operator_test_driver.c $(COMMON_SRC) $(LMUX2_SRC) $(CARRIER_SRC) $(SERVICES_SRC) $(HOST_SUBSYS_SRC) $(SUPERVISOR_SRC) $(LINK_SRC)

test-services: $(HOST_DIR)/lmuxd-operator-test

# Strict acceptance: never converts missing setuid/setgid privilege into PASS.
# Build as the normal user; run the binary in an isolated privileged environment.
test-hc2-peercred: $(HOST_DIR)/lmuxd $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_HC2_PEERCRED=1 $(HOST_DIR)/test_supervisor_integration

.PHONY: test-file-get-identity test-file-get-peercred
test-file-get-identity: $(HOST_DIR)/lmuxd-operator-test $(HOST_DIR)/lmuxd $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_FILE_GET_IDENTITY=1 $(HOST_DIR)/test_supervisor_integration

# Strict cross-UID acceptance; isolated privileged Linux runner only.
test-file-get-peercred: $(HOST_DIR)/lmuxd-operator-test $(HOST_DIR)/lmuxd $(HOST_DIR)/test_supervisor_integration
	env LMUX_SUP_IT_ONLY_FILE_GET_PEERCRED=1 $(HOST_DIR)/test_supervisor_integration

.PHONY: test-mcp-admin test-mcp-admin-auth
test-mcp-admin: host
	LMUX_MCP_IT=1 GOCACHE=$(GO_CACHE) $(GO) test ./cmd/lmux-mcp -run '^TestAdminProcess' -count=1 -v

# Run this strict target as root in an isolated Linux runner, never production.
test-mcp-admin-auth: host
	GOCACHE=$(GO_CACHE) $(GO) test -c -o $(HOST_DIR)/mcp-admin-test ./cmd/lmux-mcp
	env LMUX_ADMIN_STRICT=1 $(HOST_DIR)/mcp-admin-test -test.run '^TestAdminStrictAuthorization$$' -test.v

test-soak: test-carrier-soak $(CARRIER_PROCESS_DEPS)
	@test "$(SOAK_RUNS)" -ge 1 2>/dev/null || { echo "SOAK_RUNS must be a positive integer" >&2; exit 2; }
	@set -eu; i=1; while [ $$i -le "$(SOAK_RUNS)" ]; do \
		echo "supervisor soak group $$i/$(SOAK_RUNS)"; \
		env LMUX_SUP_IT_ONLY_PRIVATE_EXEC_EPIPE=1 $(HOST_DIR)/test_supervisor_integration; \
		env LMUX_SUP_IT_ONLY_STRUCTURED_CONCURRENT=1 $(HOST_DIR)/test_supervisor_integration; \
		env LMUX_SUP_IT_ONLY_STRUCTURED_MULTI_RECONNECT=1 $(HOST_DIR)/test_supervisor_integration; \
		env LMUX_SUP_IT_ONLY_STRUCTURED_MULTI_WORKER=1 $(HOST_DIR)/test_supervisor_integration; \
		env LMUX_SUP_IT_ONLY_LIFECYCLE_LOOP=1 $(HOST_DIR)/test_supervisor_integration; \
		env LMUX_SUP_IT_ONLY_EXEC_LIFECYCLE=1 $(HOST_DIR)/test_supervisor_integration; \
		env LMUX_SUP_IT_ONLY_FILE_WORKER=1 $(HOST_DIR)/test_supervisor_integration; \
		env LMUX_SUP_IT_ONLY_MIXED_SOAK=1 $(HOST_DIR)/test_supervisor_integration; \
		i=$$((i + 1)); \
	done
	GOCACHE=$(GO_CACHE) $(GO) test ./internal/debug -run 'TestRSPBridgeRepeatedBackpressureCycles|TestRSPBridgeFullDuplexBackpressureStress|TestDebugStartHeavyRSPBackpressureSucceeds' -count=1

selftest: $(HOST_DIR)/lmuxd $(HOST_DIR)/lmux $(HOST_DIR)/lmux-uart-dispatch $(HOST_DIR)/lmux-mcp $(HOST_DIR)/test_protocol $(HOST_DIR)/test_lmux2 $(HOST_DIR)/test_carrier $(HOST_DIR)/test_dirty $(HOST_DIR)/test_dispatcher $(HOST_DIR)/test_supervisor $(HOST_DIR)/test_link $(HOST_DIR)/test_zeromux $(HOST_DIR)/test_lmux2_integration $(HOST_DIR)/test_lmux2_pty_integration $(HOST_DIR)/test_lmux2_file_integration $(HOST_DIR)/test_supervisor_integration $(HOST_DIR)/test_dirty_integration $(HOST_DIR)/test_dispatcher_integration $(HOST_DIR)/test_lmux_client go-test
	$(HOST_DIR)/test_protocol
	$(HOST_DIR)/test_lmux2
	$(HOST_DIR)/test_carrier
	$(HOST_DIR)/test_dirty
	$(HOST_DIR)/test_dispatcher
	$(HOST_DIR)/test_dispatcher_integration
	$(HOST_DIR)/test_dirty_integration
	$(HOST_DIR)/test_supervisor
	$(HOST_DIR)/test_link
	$(HOST_DIR)/test_zeromux
	$(HOST_DIR)/test_lmux_client
	$(HOST_DIR)/test_lmux2_integration
	$(HOST_DIR)/test_lmux2_pty_integration
	$(HOST_DIR)/test_lmux2_file_integration
	$(HOST_DIR)/test_supervisor_integration
	test "$$($(HOST_DIR)/lmux --version | sed 's/^lmux //')" = "$$($(HOST_DIR)/lmuxd --version | sed 's/^lmuxd //')"
	test "$$($(HOST_DIR)/lmux --version | sed 's/^lmux //')" = "$$($(HOST_DIR)/lmux-uart-dispatch --version | sed 's/^lmux-uart-dispatch //')"
	test "$$($(HOST_DIR)/lmux --version | sed 's/^lmux //')" = "$$($(HOST_DIR)/lmux-mcp --version | sed 's/^lmux-mcp //')"
	grep -F -q "$$($(HOST_DIR)/lmux --version | sed 's/^lmux //' | sed 's/ (LMUX Wire)//')" $(GEN_DIR)/version.h
	test "$$($(HOST_DIR)/lmux 2>&1 | sed -n '1p')" = "$$($(HOST_DIR)/lmux --version)"
	test "$$($(HOST_DIR)/lmuxd 2>&1 | sed -n '1p')" = "$$($(HOST_DIR)/lmuxd --version)"

verify-release:
	@sh scripts/with-elapsed.sh verify-release sh -ec '\
		sh scripts/check-shell.sh; \
		git diff --check; \
		$(MAKE) clean; \
		$(MAKE) host; \
		$(MAKE) selftest; \
		GOCACHE=$(GO_CACHE) $(GO) test ./...; \
		$(MAKE) target; \
		$(MAKE) strip-target'

$(HOST_DIR) $(TARGET_DIR) $(GEN_DIR):
	mkdir -p $@

$(GEN_VERSION): $(VERSION_INPUTS) scripts/gen-version.sh | $(GEN_DIR)
	sh scripts/gen-version.sh

new-build bump-version:
	rm -f $(GEN_VERSION) $(GEN_DIR)/version.txt
	$(MAKE) $(GEN_VERSION)

$(HOST_DIR)/lmuxd: $(LMUXD) $(COMMON_SRC) $(LMUX2_SRC) $(CARRIER_SRC) $(SERVICES_SRC) $(HOST_SUBSYS_SRC) $(SUPERVISOR_SRC) $(LINK_SRC) $(LMUX2_RUNTIME_SRC) $(TRANSPORT_HDRS) $(CARRIER_HDRS) $(SERVICES_HDRS) $(HOST_SUBSYS_HDRS) $(SUPERVISOR_HDRS) $(LINK_HDRS) $(LXF_HDR) $(RUNTIME_HDRS) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(LMUXD) $(COMMON_SRC) $(LMUX2_SRC) $(CARRIER_SRC) $(SERVICES_SRC) $(HOST_SUBSYS_SRC) $(SUPERVISOR_SRC) $(LINK_SRC) $(LMUX2_RUNTIME_SRC)

$(HOST_DIR)/lmux: $(LMUX) $(COMMON_SRC) $(ZEROMUX_SRC) $(CARRIER_DIR)/carrier_tty.c $(TRANSPORT_DIR)/lmux.h $(LXF_HDR) $(ZEROMUX_HDRS) $(CARRIER_HDRS) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(LMUX) $(COMMON_SRC) $(ZEROMUX_SRC) $(CARRIER_DIR)/carrier_tty.c

$(HOST_DIR)/lmux-uart-dispatch: $(DISPATCHER_SRC) $(CARRIER_HDRS) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(DISPATCHER_SRC)

$(HOST_DIR)/lmux-mcp: $(GO_SRC) $(GEN_VERSION) | $(HOST_DIR)
	GOCACHE=$(GO_CACHE) $(GO) build -ldflags "-X main.buildVersion=$$(cat $(GEN_DIR)/version.txt)" -o $@ ./cmd/lmux-mcp

go-test:
	GOCACHE=$(GO_CACHE) $(GO) test ./...

$(HOST_DIR)/test_protocol: $(TEST_PROTOCOL) $(COMMON_SRC) $(TRANSPORT_DIR)/lmux.h $(LXF_HDR) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_PROTOCOL) $(COMMON_SRC)

$(HOST_DIR)/test_lmux2: $(TEST_LMUX2) $(COMMON_SRC) $(LMUX2_SRC) $(TRANSPORT_HDRS) $(LXF_HDR) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_LMUX2) $(COMMON_SRC) $(LMUX2_SRC)

$(HOST_DIR)/test_carrier: $(TEST_CARRIER) $(CARRIER_SRC) $(CARRIER_HDRS) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_CARRIER) $(CARRIER_SRC) $(TRANSPORT_DIR)/protocol.c $(LINK_DIR)/link_protocol.c

$(HOST_DIR)/test_dirty: $(TEST_DIRTY) $(CARRIER_DIR)/dirty.c $(CARRIER_DIR)/dirty.h $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_DIRTY) $(CARRIER_DIR)/dirty.c $(TRANSPORT_DIR)/protocol.c $(LINK_DIR)/link_protocol.c

$(HOST_DIR)/test_dispatcher: $(TEST_DISPATCHER) $(CARRIER_DIR)/dispatcher.c $(CARRIER_DIR)/dispatch_ipc.c $(CARRIER_HDRS) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_DISPATCHER) $(CARRIER_DIR)/dispatcher.c $(CARRIER_DIR)/dispatch_ipc.c

$(HOST_DIR)/test_supervisor: $(TEST_SUPERVISOR) $(SUPERVISOR_DIR)/supervisor_proxy.c $(SUPERVISOR_DIR)/supervisor_worker.c $(SUPERVISOR_DIR)/supervisor_storage.c $(SUPERVISOR_HDRS) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_SUPERVISOR) $(SUPERVISOR_DIR)/supervisor_proxy.c $(SUPERVISOR_DIR)/supervisor_worker.c $(SUPERVISOR_DIR)/supervisor_storage.c

$(HOST_DIR)/test_link: $(TEST_LINK) $(LINK_SRC) $(LINK_HDRS) $(TRANSPORT_DIR)/lmux.h $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_LINK) $(LINK_SRC) $(TRANSPORT_DIR)/protocol.c

$(HOST_DIR)/test_zeromux: $(TEST_ZEROMUX) $(ZEROMUX_SRC) $(ZEROMUX_HDRS) $(CARRIER_DIR)/carrier_tty.c $(CARRIER_HDRS) $(LXF_SRC) $(LXF_HDR) $(TRANSPORT_DIR)/protocol.c $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_ZEROMUX) $(ZEROMUX_SRC) $(CARRIER_DIR)/carrier_tty.c $(LXF_SRC) $(TRANSPORT_DIR)/protocol.c

$(HOST_DIR)/test_lmux2_integration: $(TEST_LMUX2_INTEGRATION) $(COMMON_SRC) $(TRANSPORT_DIR)/lmux2_protocol.c $(TRANSPORT_DIR)/lmux.h $(TRANSPORT_DIR)/lmux2_protocol.h $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_LMUX2_INTEGRATION) $(COMMON_SRC) $(TRANSPORT_DIR)/lmux2_protocol.c

$(HOST_DIR)/test_lmux2_pty_integration: $(TEST_LMUX2_PTY_INTEGRATION) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_LMUX2_PTY_INTEGRATION)

$(HOST_DIR)/test_lmux2_file_integration: $(TEST_LMUX2_FILE_INTEGRATION) $(COMMON_SRC) $(TRANSPORT_DIR)/lmux.h $(LXF_HDR) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_LMUX2_FILE_INTEGRATION) $(COMMON_SRC)

$(HOST_DIR)/test_supervisor_integration: $(TEST_SUPERVISOR_INTEGRATION) $(COMMON_SRC) $(CARRIER_SRC) $(TRANSPORT_DIR)/lmux.h $(LXF_HDR) $(LINK_DIR)/link_protocol.c $(LINK_HDRS) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_SUPERVISOR_INTEGRATION) $(COMMON_SRC) $(CARRIER_SRC) $(LINK_DIR)/link_protocol.c

$(HOST_DIR)/test_dirty_integration: $(TEST_DIRTY_INTEGRATION) $(CARRIER_DIR)/dirty.c $(CARRIER_DIR)/dirty.h $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_DIRTY_INTEGRATION) $(CARRIER_DIR)/dirty.c $(TRANSPORT_DIR)/protocol.c $(LINK_DIR)/link_protocol.c

$(HOST_DIR)/test_dispatcher_integration: $(TEST_DISPATCHER_INTEGRATION) $(CARRIER_DIR)/dispatch_ipc.c $(CARRIER_DIR)/dispatch_ipc.h $(CARRIER_DIR)/dirty.c $(CARRIER_DIR)/dirty.h $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_DISPATCHER_INTEGRATION) $(CARRIER_DIR)/dispatch_ipc.c $(CARRIER_DIR)/dirty.c $(TRANSPORT_DIR)/protocol.c $(LINK_DIR)/link_protocol.c

$(HOST_DIR)/test_lmux_client: $(TEST_LMUX_CLIENT) $(LMUX) $(COMMON_SRC) $(TRANSPORT_DIR)/lmux.h $(LXF_HDR) $(GEN_VERSION) | $(HOST_DIR)
	$(HOST_CC) $(COMMON_CFLAGS) $(HOST_CFLAGS) -o $@ $(TEST_LMUX_CLIENT) $(COMMON_SRC)

$(TARGET_DIR)/lmuxd: $(LMUXD) $(COMMON_SRC) $(LMUX2_SRC) $(CARRIER_SRC) $(SERVICES_SRC) $(HOST_SUBSYS_SRC) $(SUPERVISOR_SRC) $(LINK_SRC) $(LMUX2_RUNTIME_SRC) $(TRANSPORT_HDRS) $(CARRIER_HDRS) $(SERVICES_HDRS) $(HOST_SUBSYS_HDRS) $(SUPERVISOR_HDRS) $(LINK_HDRS) $(LXF_HDR) $(RUNTIME_HDRS) $(GEN_VERSION) | $(TARGET_DIR)
	$(TARGET_CC) $(COMMON_CFLAGS) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -o $@ $(LMUXD) $(COMMON_SRC) $(LMUX2_SRC) $(CARRIER_SRC) $(SERVICES_SRC) $(HOST_SUBSYS_SRC) $(SUPERVISOR_SRC) $(LINK_SRC) $(LMUX2_RUNTIME_SRC)

$(TARGET_DIR)/lmux: $(LMUX) $(COMMON_SRC) $(ZEROMUX_SRC) $(CARRIER_DIR)/carrier_tty.c $(TRANSPORT_DIR)/lmux.h $(LXF_HDR) $(ZEROMUX_HDRS) $(CARRIER_HDRS) $(GEN_VERSION) | $(TARGET_DIR)
	$(TARGET_CC) $(COMMON_CFLAGS) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -o $@ $(LMUX) $(COMMON_SRC) $(ZEROMUX_SRC) $(CARRIER_DIR)/carrier_tty.c

$(TARGET_DIR)/lmux-uart-dispatch: $(DISPATCHER_SRC) $(CARRIER_HDRS) $(GEN_VERSION) | $(TARGET_DIR)
	$(TARGET_CC) $(COMMON_CFLAGS) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -o $@ $(DISPATCHER_SRC)

$(TARGET_DIR)/test_lmux2: $(TEST_LMUX2) $(COMMON_SRC) $(LMUX2_SRC) $(TRANSPORT_HDRS) $(LXF_HDR) $(GEN_VERSION) | $(TARGET_DIR)
	$(TARGET_CC) $(COMMON_CFLAGS) $(TARGET_CFLAGS) $(TARGET_LDFLAGS) -o $@ $(TEST_LMUX2) $(COMMON_SRC) $(LMUX2_SRC)

strip-target: target
	$(TARGET_STRIP) $(TARGET_DIR)/lmuxd $(TARGET_DIR)/lmux $(TARGET_DIR)/lmux-uart-dispatch

clean:
	rm -rf build
