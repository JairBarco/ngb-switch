// SPDX-License-Identifier: GPL-3.0-or-later
#include "diag_report.hpp"

#include <algorithm>

#include "json_writer.hpp"

namespace ngb::platform {

double median_of(std::vector<double> v) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2.0;
}

namespace {
void rc_obj(JsonWriter& j, const char* name, const DiagRc& r) {
    j.key(name).begin_object();
    j.key("attempted").value(r.attempted);
    j.key("rc").hex(r.rc);
    j.end_object();
}
}  // namespace

std::string to_json(const DiagReport& r) {
    JsonWriter j;
    j.begin_object();
    j.key("tool").value(r.tool);
    j.key("tool_version").value(r.tool_version);
    j.key("schema_version").value(r.schema_version);

    j.key("system").begin_object();
    j.key("firmware").value(r.firmware_display);
    j.key("firmware_major").value(r.fw_major);
    j.key("firmware_minor").value(r.fw_minor);
    j.key("firmware_micro").value(r.fw_micro);
    j.key("platform").value(r.fw_platform);
    j.key("hos_version").hex(r.hos_version);
    j.key("applet_type").value(r.applet_type);
    j.key("launch_mode").value(r.launch_mode);
    j.key("operation_mode").value(r.operation_mode);
    j.key("performance_mode").value(r.performance_mode);
    j.end_object();

    j.key("clocks_read_only").begin_array();
    for (const auto& c : r.clocks) {
        j.begin_object();
        j.key("module").value(c.module);
        j.key("method").value(c.method);
        j.key("hz").value(c.hz);
        j.key("mhz").value(c.hz / 1.0e6);
        j.key("attempted").value(c.rc.attempted);
        j.key("rc").hex(c.rc.rc);
        j.end_object();
    }
    j.end_array();

    j.key("cpu").begin_object();
    j.key("core_mask").hex(r.core_mask);
    j.key("core_count").value(r.core_count);
    j.key("priority_mask").hex(r.priority_mask);
    j.key("priority_min").value(r.priority_min);
    j.key("priority_max").value(r.priority_max);
    j.key("main_thread_priority").value(r.main_thread_priority);
    j.key("tick_freq_hz").value(r.tick_freq);
    j.end_object();

    j.key("memory").begin_object();
    j.key("total").value(r.mem_total);
    j.key("used").value(r.mem_used);
    j.key("used_note").value("svcGetInfo UsedMemorySize counts the whole heap in homebrew; not a free-memory figure");
    j.key("total_non_system").value(r.mem_total_non_system);
    j.key("used_non_system").value(r.mem_used_non_system);
    j.key("system_resource_total").value(r.mem_system_resource_total);
    j.key("heap_region_size").value(r.mem_heap_region_size);
    j.key("alias_region_size").value(r.mem_alias_region_size);
    j.key("aslr_region_size").value(r.mem_aslr_region_size);
    j.key("stack_region_size").value(r.mem_stack_region_size);
    j.end_object();

    j.key("executable_memory").begin_object();
    j.key("probed").value(r.jit.probed);
    j.key("type").value(r.jit.type);
    j.key("own_process_handle_valid").value(r.jit.own_process_handle_valid);
    j.key("syscall_hints").begin_array();
    for (const auto& h : r.jit.hints) {
        j.begin_object();
        j.key("svc").hex(h.svc);
        j.key("name").value(h.name);
        j.key("hinted").value(h.hinted);
        j.end_object();
    }
    j.end_array();
    rc_obj(j, "jitCreate", r.jit.create);
    rc_obj(j, "jitTransitionToWritable", r.jit.to_writable);
    rc_obj(j, "jitTransitionToExecutable", r.jit.to_executable);
    j.key("rw_rx_alias_distinct").value(r.jit.rw_rx_alias_distinct);
    j.key("executed_generated_code").value(r.jit.executed);
    j.key("exec_result").hex(r.jit.exec_result);
    j.end_object();

    j.key("cpu_spin").begin_object();
    j.key("ran").value(r.spin.ran);
    j.key("iterations").value(r.spin.iterations);
    j.key("run_ns").begin_array();
    for (uint64_t n : r.spin.run_ns) j.value(n);
    j.end_array();
    j.key("checksum").hex(r.spin.checksum);
    j.key("best_miter_per_s").value(r.spin.best_miter_per_s);
    j.key("median_miter_per_s").value(r.spin.median_miter_per_s);
    j.end_object();

    j.key("guest_window").begin_object();
    j.key("probed").value(r.window.probed);
    j.key("requested").value(r.window.requested);
    j.key("reserved").value(r.window.reserved);
    j.key("base").hex(r.window.base);
    j.key("range_free").value(r.window.range_free);
    j.key("backing").value(r.window.backing);
    j.key("backed_bytes").value(r.window.backed_bytes);
    rc_obj(j, "svcCreateCodeMemory", r.window.create);
    rc_obj(j, "map_owner_rw", r.window.map);
    j.key("tail_unmapped").value(r.window.tail_unmapped);
    j.key("rw_ok").value(r.window.rw_ok);
    j.key("b2_load_ok").value(r.window.b2_load_ok);
    rc_obj(j, "unmap_owner", r.window.unmap);
    j.end_object();

    j.key("mmio_fault").begin_object();
    j.key("probed").value(r.fault.probed);
    j.key("handler_entered").value(r.fault.handler_entered);
    j.key("error_desc").hex(r.fault.error_desc);
    j.key("fault_addr_in_window").hex(r.fault.fault_addr);
    j.key("first_result").value(r.fault.first_result);
    j.key("resumed").value(r.fault.resumed);
    j.key("load_ok").value(r.fault.load_ok);
    j.key("store_ok").value(r.fault.store_ok);
    j.key("faults_handled").value(r.fault.faults_handled);
    j.key("timed_iterations").value(r.fault.timed_iterations);
    j.key("ns_per_fault").value(r.fault.ns_per_fault);
    j.key("ns_per_direct_call").value(r.fault.ns_per_direct_call);
    j.end_object();

    j.key("input").begin_object();
    j.key("style_set").hex(r.input.style_set);
    j.key("connected").value(r.input.connected);
    j.key("handheld").value(r.input.handheld);
    j.key("mapped_summary").value(r.input.mapped_summary);
    j.end_object();

    j.key("notes").begin_array();
    for (const auto& n : r.notes) j.value(n);
    j.end_array();

    j.end_object();
    return j.str() + "\n";
}

}  // namespace ngb::platform
