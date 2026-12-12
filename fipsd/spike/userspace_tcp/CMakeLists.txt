# Spike nostrc-28k61, reduced to its two-process / mixed TUN interop tool: one
# embedded node from a fipsd YAML config, built by the assembly with the
# userspace TCP stack (src/ustack, nostrc-n64iq.3). Only built with
# -DFIPSD_ENABLE_USERSPACE_TCP_SPIKE=ON. The in-process cases are
# FipsdUstackTest; mixed_tun_interop.sh drives this binary.
add_executable(fipsd_spike_userspace_peer spike_peer.c)
target_link_libraries(fipsd_spike_userspace_peer PRIVATE fipsd_lib)
set_target_properties(fipsd_spike_userspace_peer PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
apply_warnings(fipsd_spike_userspace_peer)
apply_sanitizers(fipsd_spike_userspace_peer)
