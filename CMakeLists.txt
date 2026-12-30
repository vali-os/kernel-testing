include(FetchContent)

# The buffer manager uses the real generated wire types, not hand-maintained
# test replicas. Keep host-test output separate from target protocol generation.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME mutex_waiter_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/mutex_waiter_test.py --mutation-check)
add_test(NAME amd64_stack_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/amd64_stack_test.py --mutation-check)
add_test(NAME firmware_boundary_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/firmware/test.sh)
add_test(NAME user_copy_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/user_copy_test.py)
add_test(NAME user_copy_callers_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/user_copy_callers_test.py --mutation-check)
add_test(NAME arm64_user_copy_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_user_copy.sh)
add_test(NAME arm64_user_copy_faults_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_user_copy_faults.py --mutation-check)
add_test(NAME arm64_memcpy_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/arm64-runtime/test_memcpy.sh)
add_test(NAME inheritance_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/inheritance_test.py)
add_test(NAME process_startup_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/process_startup_test.py --mutation-check)
add_test(NAME processd_exit_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/processd_exit_test.py --mutation-check)
add_test(NAME process_library_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/process_library_test.py --mutation-check)
add_test(NAME process_security_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/process_security_test.py)
add_test(NAME driver_identity_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/firmware/driver_identity_test.py --mutation-check)
add_test(NAME handle_provider_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/handle_provider_test.py)
add_test(NAME handle_provider_arch_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/handle_provider_arch_test.sh)
add_test(NAME handle_lifetime_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/handle_lifetime_test.py)
add_test(NAME grant_contract_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/grant_contract_test.py)
add_test(NAME rbtree_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/rbtree_test.py --mutation-check)
add_test(NAME libds_utf8_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libds_utf8_test.py --mutation-check)
add_test(NAME sparse_array_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sparse_array_test.py --mutation-check)
add_test(NAME dma_address_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_address_test.py)
add_test(NAME dma_iova_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_iova_test.py --mutation-check)
add_test(NAME dma_iommu_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_iommu_test.py --mutation-check)
add_test(NAME dma_iommu_bound_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_iommu_bound_test.py --mutation-check)
add_test(NAME dma_iommu_start_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_iommu_start_test.py --mutation-check)
add_test(NAME dma_domain_layout_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_domain_layout_test.py --mutation-check)
add_test(NAME dma_iommu_memory_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/iommu/memory_test.py --mutation-check)
add_test(NAME dma_iommu_page_table_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/iommu/page_table_test.py --mutation-check)
add_test(NAME dma_iommu_table_mapping_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/iommu/table_mapping_test.py --mutation-check)
add_test(NAME dma_iommu_unit_base_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/iommu/unit_base_test.py --mutation-check)
add_test(NAME dma_iommu_boot_units_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/iommu/boot_units_test.py --mutation-check)
add_test(NAME arm_smmu_discovery_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/smmu/discovery_test.py --mutation-check)
add_test(NAME arm_smmu_units_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/smmu/units_test.py --mutation-check)
add_test(NAME arm_smmu_devicetree_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/smmu/devicetree_test.py --mutation-check)
add_test(NAME arm_smmu_stage2_format_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/smmu/stage2_format_test.py --mutation-check)
add_test(NAME arm_smmuv3_backend_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/smmu/v3/backend_test.py --mutation-check)
add_test(NAME arm_smmu500_backend_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/smmu/mmu500/backend_test.py --mutation-check)
add_test(NAME arm_smmu_mixed_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/smmu/mixed_test.py --mutation-check)
add_test(NAME dma_bound_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_bound_test.py --mutation-check)
add_test(NAME dma_attachment_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_attachment_test.py --mutation-check)
add_test(NAME dma_service_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_service_test.py --mutation-check)
add_test(NAME dma_syscall_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_syscall_test.py)
add_test(NAME uhci_bounce_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/uhci_bounce_test.py)
add_test(NAME fs_shm_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/fs_shm_test.py --mutation-check)
add_test(NAME filed_storage_unregister_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/filed_storage_unregister_test.py --mutation-check)
add_test(NAME filed_storage_lifecycle_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/filed_storage_lifecycle_test.py --mutation-check)
add_test(NAME filed_storage_bind_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/filed_storage_bind_test.py --mutation-check)
add_test(NAME filed_storage_results_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/filed_storage_results_test.py --mutation-check)
add_test(NAME filed_vfs_move_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/filed_vfs_move_test.py --mutation-check)
add_test(NAME mfs_move_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/mfs_move_test.py --mutation-check)
add_test(NAME mfs_lock_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/mfs_lock_test.py --mutation-check)
add_test(NAME mfs_entries_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/mfs_entries_test.py --mutation-check)
add_test(NAME mfs_data_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/mfs_data_test.py --mutation-check)
add_test(NAME mfs_runs_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/mfs_runs_test.py --mutation-check)
add_test(NAME filed_driver_ops_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/filed_driver_ops_test.py --mutation-check)
add_test(NAME ddk_storage_retry_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ddk_storage_retry_test.py --mutation-check)
add_test(NAME ahci_dma_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ahci_dma_test.py)
add_test(NAME ddk_dma_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ddk_dma_test.py --mutation-check)
add_test(NAME ddk_dma_chunk_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ddk_dma_chunk_test.py --mutation-check)
add_test(NAME ddk_client_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ddk_client_test.py --mutation-check)
add_test(NAME ddk_time_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ddk_time_test.py --mutation-check)
add_test(NAME sdhci_adma_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sdhci_adma_test.py --mutation-check)
add_test(NAME nvme_queue_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/nvme_queue_test.py --mutation-check)
add_test(NAME nvme_controller_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/nvme_controller_test.py --mutation-check)
add_test(NAME nvme_prp_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/nvme_prp_test.py --mutation-check)
add_test(NAME nvme_request_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/nvme_request_test.py --mutation-check)
add_test(NAME nvme_namespace_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/nvme_namespace_test.py --mutation-check)
add_test(NAME nvme_recovery_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/nvme_recovery_test.py --mutation-check)
add_test(NAME log_format_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/log_format_test.py --mutation-check)
add_test(NAME kernel_log_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/kernel_log_test.py --mutation-check)
add_test(NAME system_power_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/system_power_test.py --mutation-check)
add_test(NAME power_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/power_boot_test.py --mutation-check)
add_test(NAME syslogd_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/syslogd_test.py --mutation-check)
add_test(NAME ioset_ctrl_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ioset_ctrl_test.py --mutation-check)
add_test(NAME os_event_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/os_event_test.py --mutation-check)
add_test(NAME libc_event_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_event_test.py --mutation-check)
add_test(NAME userevent_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/userevent_test.py --mutation-check)
add_test(NAME stdio_flush_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/stdio_flush_test.py --mutation-check)
add_test(NAME libc_null_stdio_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_null_stdio_test.py --mutation-check)
add_test(NAME libc_descriptor_table_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_descriptor_table_test.py --mutation-check)
add_test(NAME libc_descriptor_use_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_descriptor_use_test.py --mutation-check)
add_test(NAME libc_descriptor_wait_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_descriptor_wait_test.py --mutation-check)
add_test(NAME libc_descriptor_stream_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_descriptor_stream_test.py --mutation-check)
add_test(NAME libc_descriptor_file_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_descriptor_file_test.py --mutation-check)
add_test(NAME libos_result_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libos_result_test.py --mutation-check)
add_test(NAME sd_card_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sd_card_test.py --mutation-check)
add_test(NAME sd_storage_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sd_storage_test.py --mutation-check)
add_test(NAME sd_slot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sd_slot_test.py --mutation-check)
add_test(NAME sd_mmc_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sd_mmc_test.py --mutation-check)
add_test(NAME sdhci_controller_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sdhci_controller_test.py --mutation-check)
add_test(NAME sdhci_request_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sdhci_request_test.py --mutation-check)
add_test(NAME sdhci_bcm2711_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sdhci_bcm2711_test.py --mutation-check)
add_test(NAME pl011_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/pl011_test.py --mutation-check)
add_test(NAME qcom_geni_i2c_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/qcom_geni_i2c_test.py --mutation-check)
add_test(NAME brcmstb_i2c_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/brcmstb_i2c_test.py --mutation-check)
add_test(NAME i2c_hid_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/i2c_hid_test.py --mutation-check)
add_test(NAME rp1_serial_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/firmware/rp1-serial-test.sh --mutation-check)
add_test(NAME rp1_bar_placement_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/firmware/rp1-bar-placement-test.sh --mutation-check)
add_test(NAME sdhci_bcm2712_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sdhci_bcm2712_test.py --mutation-check)
add_test(NAME sdhci_platform_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sdhci_platform_test.py --mutation-check)
add_test(NAME rpi_firmware_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/rpi_firmware_test.py --mutation-check)
add_test(NAME brcm_soc_pm_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/brcm_soc_pm_test.py --mutation-check)
add_test(NAME brcm_soc_dvp_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/brcm_soc_dvp_test.py --mutation-check)
add_test(NAME reset_controller_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/firmware/reset-controller-test.sh --mutation-check)
add_test(NAME hvsprobe_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/hvsprobe_test.py --mutation-check)
add_test(NAME ps2_mouse_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ps2_mouse_test.py --mutation-check)
add_test(NAME ps2_port_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ps2_port_test.py --mutation-check)
add_test(NAME ps2_register_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ps2_register_test.py --mutation-check)
add_test(NAME hid_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/hid_test.py --mutation-check)
add_test(NAME hid_core_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/hid_core_test.py --mutation-check)
add_test(NAME os_buffer_access_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/os_buffer_access_test.py)
add_test(NAME dma_fence_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_fence_test.py)
add_test(NAME os_fence_shared_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/os_fence_shared_test.py)
add_test(NAME shm_device_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/shm_device_test.py)
add_test(NAME shm_host_runner_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/shm_host_runner_test.py)
add_test(NAME code_mapping_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/code_mapping_test.py --mutation-check)
add_test(NAME user_stack_free_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/user_stack_free_test.py --mutation-check)
add_test(NAME page_fault_commit_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/page_fault_commit_test.py --mutation-check)
add_test(NAME syscall_range_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/syscall_range_test.py --mutation-check)
add_test(NAME cache_model_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/cache_model_test.py --mutation-check)
add_test(NAME file_transfer_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/file_transfer_test.py --mutation-check)
add_test(NAME tls_host_header_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/tls_host_header_test.py --mutation-check)
add_test(NAME socket_io_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/socket_io_test.py --mutation-check)
add_test(NAME socket_manager_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/socket_manager_test.py --mutation-check)
add_test(NAME libc_socket_errno_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_socket_errno_test.py --mutation-check)
add_test(NAME libc_file_transfer_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_file_transfer_test.py)
add_test(NAME shm_client_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/shm_client_test.py --mutation-check)
add_test(NAME shm_restricted_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/shm_restricted_test.py)
add_test(NAME shm_creation_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/shm_creation_test.py)
add_test(NAME usb_scheduler_memory_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/usb_scheduler_memory_test.py)
add_test(NAME xhci_mmio_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/xhci_mmio_test.sh)
add_test(NAME memory_region_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/memory_region_test.py)
add_test(NAME x86_device_pool_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_device_pool_test.py --mutation-check)
add_test(NAME x86_device_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_device_test.py --mutation-check)
add_test(NAME vtd_dmar_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/vtd/dmar_test.py --mutation-check)
add_test(NAME vtd_backend_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/vtd/backend_test.py --mutation-check)
add_test(NAME vtd_units_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/vtd/units_test.py --mutation-check)
add_test(NAME arm64_device_pool_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_device_pool.py --mutation-check)
add_test(NAME device_pool_replay_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/device_pool_replay_test.py --mutation-check)
add_test(NAME memory_stack_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/memory_stack_test.py)
add_test(NAME memory_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/memory_boot_test.py)
add_test(NAME system_memory_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/system_memory_test.py)
add_test(NAME shm_memory_ownership_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/shm_memory_ownership_test.py)
add_test(NAME interrupt_registration_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/interrupt_registration_test.sh)
add_test(NAME interrupt_table_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/interrupt_table_test.py --mutation-check)
add_test(NAME interrupt_group_lock_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/interrupt_group_lock_test.py --mutation-check)
add_test(NAME netadapter_packet_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/netadapter/packet_test.py)
add_test(NAME netd_core_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/net/core_test.py)
add_test(NAME netd_core_tsan_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/net/core_test.py --tsan command_test stack_shutdown_test)
add_test(NAME netd_core_ubsan_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/net/core_test.py --ubsan)
add_test(NAME netd_stack_adapter_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/net/stack_adapter_test.py)
add_test(NAME netd_stack_adapter_tsan_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/net/stack_adapter_test.py --tsan)
add_test(NAME netadapter_registry_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/netadapter/registry_test.py)
add_test(NAME virtio_net_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/netadapter/virtio_test.py)
add_test(NAME virtio_net_session_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/netadapter/virtio_test.py --sessions-only)
add_test(NAME virtio_net_registry_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/netadapter/virtio_registry_test.sh)
add_test(NAME ipc_receive_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ipc_receive_test.py)
add_test(NAME netadapter_contract_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/netadapter_contract_test.py)
set(NET_BUFFER_PROTOCOL_DIR "${CMAKE_CURRENT_BINARY_DIR}/netadapter-protocol")
set(NET_BUFFER_PROTOCOL_HEADER "${NET_BUFFER_PROTOCOL_DIR}/ctt_netadapter_service.h")
add_custom_command(
        OUTPUT "${NET_BUFFER_PROTOCOL_DIR}/sys_process_service.h" "${NET_BUFFER_PROTOCOL_HEADER}" "${NET_BUFFER_PROTOCOL_DIR}/ctt_netadapter_service_server.h"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${NET_BUFFER_PROTOCOL_DIR}"
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/librt/libgracht/generator/parser.py"
                --service "${CMAKE_SOURCE_DIR}/protocols/contracts/netadapter.gr"
                --out "${NET_BUFFER_PROTOCOL_DIR}" --lang-c --server
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/librt/libgracht/generator/parser.py"
                --service "${CMAKE_SOURCE_DIR}/protocols/process.gr"
                --out "${NET_BUFFER_PROTOCOL_DIR}" --lang-c
        DEPENDS ${CMAKE_SOURCE_DIR}/protocols/process.gr
                ${CMAKE_SOURCE_DIR}/protocols/contracts/netadapter.gr
                ${CMAKE_SOURCE_DIR}/protocols/types.gr
                ${CMAKE_SOURCE_DIR}/librt/libgracht/generator/parser.py
                ${CMAKE_SOURCE_DIR}/librt/libgracht/generator/languages/langc.py
        VERBATIM)
add_custom_target(net_test_protocol DEPENDS "${NET_BUFFER_PROTOCOL_HEADER}"
        "${NET_BUFFER_PROTOCOL_DIR}/ctt_netadapter_service_server.h")
add_executable(net_buffers_test
        net_buffers_test.c
        net_shm_mock.c
        netadapter/log_capture.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/buffers.c)
add_dependencies(net_buffers_test net_test_protocol)
target_compile_features(net_buffers_test PRIVATE c_std_11)
target_compile_definitions(net_buffers_test PRIVATE _POSIX_C_SOURCE=200809L)
# testing/netadapter/log comes first, so its os/syslog.h replaces the one of the
# DDK and the log lines of the session core go to the log capture.
target_include_directories(net_buffers_test PRIVATE
        ${CMAKE_SOURCE_DIR}/testing/netadapter/log
        ${CMAKE_SOURCE_DIR}/testing/include
        ${CMAKE_SOURCE_DIR}/services/netd
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session
        ${CMAKE_SOURCE_DIR}/librt/libos/include
        ${CMAKE_SOURCE_DIR}/librt/libgracht/include
        ${CMAKE_SOURCE_DIR}/librt/libddk/system/include)
target_include_directories(net_buffers_test SYSTEM PRIVATE "${NET_BUFFER_PROTOCOL_DIR}")
add_test(NAME net_buffers_test COMMAND net_buffers_test)

add_executable(net_adapter_test
        net_adapter_test.c net_shm_mock.c netadapter/log_capture.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/session.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/rx.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/tx.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/leases.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/batches.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/request-scheduler.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/events.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/buffers.c)
add_dependencies(net_adapter_test net_test_protocol)
target_compile_features(net_adapter_test PRIVATE c_std_11)
target_compile_definitions(net_adapter_test PRIVATE _POSIX_C_SOURCE=200809L)
target_include_directories(net_adapter_test PRIVATE
        ${CMAKE_SOURCE_DIR}/testing/netadapter/log
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session
        ${CMAKE_SOURCE_DIR}/testing/include
        ${CMAKE_SOURCE_DIR}/services/netd
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session
        ${CMAKE_SOURCE_DIR}/librt/libos/include
        ${CMAKE_SOURCE_DIR}/librt/libgracht/include
        ${CMAKE_SOURCE_DIR}/librt/libddk/system/include)
target_include_directories(net_adapter_test SYSTEM PRIVATE "${NET_BUFFER_PROTOCOL_DIR}")
add_test(NAME net_adapter_test COMMAND net_adapter_test)

# Same controller implementation as the guest service, driven by the real core.
add_executable(netadapter_fake_test
        netadapter/fake_test.c net_shm_mock.c netadapter/log_capture.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/session.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/rx.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/tx.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/leases.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/batches.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/request-scheduler.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/events.c
        ${CMAKE_SOURCE_DIR}/services/netd/adapters/session/buffers.c)
add_dependencies(netadapter_fake_test net_test_protocol)
target_compile_features(netadapter_fake_test PRIVATE c_std_11)
target_compile_definitions(netadapter_fake_test PRIVATE _POSIX_C_SOURCE=200809L)
target_include_directories(netadapter_fake_test PRIVATE
        ${CMAKE_SOURCE_DIR}/testing/netadapter/log
        ${CMAKE_SOURCE_DIR}/testing ${CMAKE_SOURCE_DIR}/testing/include
        ${CMAKE_SOURCE_DIR}/services/netd ${CMAKE_SOURCE_DIR}/services/netd/adapters/session
        ${CMAKE_SOURCE_DIR}/librt/libos/include ${CMAKE_SOURCE_DIR}/librt/libgracht/include
        ${CMAKE_SOURCE_DIR}/librt/libddk/system/include)
target_include_directories(netadapter_fake_test SYSTEM PRIVATE "${NET_BUFFER_PROTOCOL_DIR}")
add_test(NAME netadapter_fake_test COMMAND netadapter_fake_test)

FetchContent_Declare(
        cmocka
        GIT_REPOSITORY https://gitlab.com/cmocka/cmocka.git
        GIT_TAG        f5e2cd77c88d9f792562888d2b70c5a396bfbf7a #cmocka-1.1.5
)
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(WITH_STATIC_LIB OFF)
set(WITH_CMOCKERY_SUPPORT OFF)
set(WITH_EXAMPLES OFF)
set(UNIT_TESTING OFF)
set(PICKY_DEVELOPER OFF)
FetchContent_MakeAvailable(cmocka)

add_executable(hid_parser_test
        ${CMAKE_CURRENT_SOURCE_DIR}/hid_parser_test.c
        ${CMAKE_SOURCE_DIR}/librt/libddk/hid/hid.c
        ${CMAKE_SOURCE_DIR}/librt/libddk/hid/report_parser.c
        ${CMAKE_SOURCE_DIR}/librt/libddk/hid/report_handler.c)
target_include_directories(hid_parser_test PRIVATE
        ${CMAKE_SOURCE_DIR}/testing/include
        ${CMAKE_SOURCE_DIR}/librt/libddk/hid
        ${CMAKE_SOURCE_DIR}/librt/libddk/hid/include
        ${CMAKE_SOURCE_DIR}/librt/libddk/system/include
        ${CMAKE_SOURCE_DIR}/librt/libos/include
        ${CMAKE_SOURCE_DIR}/librt/libds/include
        ${CMAKE_SOURCE_DIR}/boot/include)
target_link_libraries(hid_parser_test PRIVATE cmocka)
add_test(NAME hid_parser_test COMMAND hid_parser_test)

add_library(locale_test OBJECT
    ${CMAKE_CURRENT_SOURCE_DIR}/locale_test.c
    ${CMAKE_SOURCE_DIR}/librt/libc/ctype/common/ctype_.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/duplocale.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/freelocale.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/lctype.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/lmessages.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/lmonetary.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/lnumeric.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/locale.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/localeconv.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/newlocale.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/timelocal.c
    ${CMAKE_SOURCE_DIR}/librt/libc/locale/uselocale.c
    ${CMAKE_SOURCE_DIR}/librt/libc/stdlib/getenv.c
    ${CMAKE_SOURCE_DIR}/librt/libc/stdlib/mb/mbtowc.c
    ${CMAKE_SOURCE_DIR}/librt/libc/stdlib/wide/wctomb.c)
target_compile_definitions(locale_test PRIVATE _MB_CAPABLE __OSLIB_C_IMPLEMENTATION)
target_include_directories(locale_test PRIVATE
        ${CMAKE_SOURCE_DIR}/librt/libc/include
        ${CMAKE_SOURCE_DIR}/librt/libddk/system/include
        ${CMAKE_SOURCE_DIR}/librt/libos/include)

configure_file(run-tests.sh ${CMAKE_BINARY_DIR}/run-tests.sh COPYONLY)

add_test(NAME shm_region_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/shm_region_test.py)
add_test(NAME shm_region_usage_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/shm_region_usage_test.py --mutation-check)
add_test(NAME dma_operation_gate_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_operation_gate_test.py --mutation-check)

add_test(NAME dma_region_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_region_test.py --mutation-check)
add_test(NAME ddk_dma_region_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ddk_dma_region_test.py)

add_test(NAME acpi_cache_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/acpi/test_cache.py --output-dir ${CMAKE_CURRENT_BINARY_DIR}/acpi-cache)
add_test(NAME acpi_early_init_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/acpi/test_early_init.py)
add_test(NAME acpi_mapping_spcr_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/acpi/test_mapping_spcr.py --mutation-check)
add_test(NAME acpi_osc_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/acpi/test_osc.py --mutation-check)
add_test(NAME acpi_pci_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/acpi/test_pci.py --mutation-check)
add_test(NAME apic_init_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/apic_init_test.py --mutation-check)
add_test(NAME arm64_boot_layout_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/arm64-boot/test_layout.py)
add_test(NAME arm64_bcm2711_msi_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_bcm2711_msi.py --output ${CMAKE_CURRENT_BINARY_DIR}/bcm2711-msi)
add_test(NAME arm64_code_sync_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_code_sync.py --mutation-check)
add_test(NAME arm64_boot_memory_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_boot_memory.py --mutation-check)
add_test(NAME arm64_exceptions_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_exceptions.sh --mutation-check)
add_test(NAME arm64_mip_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_mip.py --output ${CMAKE_CURRENT_BINARY_DIR}/mip)
add_test(NAME arm64_scheduler_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_scheduler.sh)
add_test(NAME arm64_thread_lifecycle_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_thread_lifecycle.sh)
add_test(NAME arm64_userevent_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/arm64-kernel/test_userevent.sh)
add_test(NAME arm64_math_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/arm64-runtime/test_math.py)
add_test(NAME arm64_timer_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/arm64_timer_test.py)
add_test(NAME async_completion_ring_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/async_completion_ring_test.py --mutation-check)
add_test(NAME async_queue_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/async_queue_test.py --mutation-check)
add_test(NAME capability_manifest_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/capability_manifest_test.py --mutation-check)
add_test(NAME client_shm_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/client_shm_test.py --mutation-check)
add_test(NAME cpu_idle_finish_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/cpu_idle_finish_test.py --mutation-check)
add_test(NAME cpu_idle_wake_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/cpu_idle_wake_test.py --mutation-check)
add_test(NAME devicetree_console_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/devicetree/test_console.py --mutation-check)
add_test(NAME devicetree_tree_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/devicetree/test_tree.py)
add_test(NAME dma_access_runtime_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_access_runtime_test.py)
add_test(NAME dma_dispatch_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_dispatch_test.py)
add_test(NAME dma_release_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/dma_release_test.py)
add_test(NAME ethernet_e1000e_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/ethernet/e1000e-test.sh)
add_test(NAME ethernet_rp1_gem_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/ethernet/rp1-gem-test.sh)
add_test(NAME ethernet_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/ethernet/test.sh)
add_test(NAME ethernet_hardware_peer_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ethernet/test_hardware_peer.py)
add_test(NAME filed_client_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/filed_client_test.py --mutation-check)
add_test(NAME filed_handles_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/filed_handles_test.py --mutation-check)
add_test(NAME filed_storage_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/filed_storage_test.py --mutation-check)
add_test(NAME filed_vfs_teardown_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/filed_vfs_teardown_test.py --mutation-check)
add_test(NAME firmware_supply_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/firmware/supply-test.sh --mutation-check)
add_test(NAME gic_secondary_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/gic/test_secondary.py --build ${CMAKE_CURRENT_BINARY_DIR}/gic-secondary)
add_test(NAME handle_context_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/handle_context_test.py --mutation-check)
add_test(NAME handle_grants_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/handle_grants_test.py --mutation-check)
add_test(NAME interrupt_architecture_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/interrupt_architecture_test.sh)
add_test(NAME interrupt_qemu_runner_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/interrupt_qemu_runner_test.py)
add_test(NAME ipc_boundary_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ipc_boundary_test.py --mutation-check)
add_test(NAME ipc_grants_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ipc_grants_test.py)
add_test(NAME ipc_security_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ipc_security_test.py)
add_test(NAME ipc_send_length_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ipc_send_length_test.py --mutation-check)
add_test(NAME ipc_send_nowait_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ipc_send_nowait_test.py --mutation-check)
add_test(NAME gracht_vali_link_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/gracht_vali_link_test.py --mutation-check)
add_test(NAME gracht_buffer_pool_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/gracht_buffer_pool_test.py --mutation-check)
add_test(NAME gracht_server_buffers_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/gracht_server_buffers_test.py --mutation-check)
add_test(NAME gracht_worker_pool_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/gracht_worker_pool_test.py --mutation-check)
add_test(NAME gracht_threads_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/gracht_threads_test.py --mutation-check)
add_test(NAME kernel_stack_cache_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/kernel_stack_cache_test.py --mutation-check)
add_test(NAME memory_space_client_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/memory_space_client_test.py)
add_test(NAME mfs_create_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/mfs_create_test.py --mutation-check)
add_test(NAME ms_context_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ms_context_test.py --mutation-check)
add_test(NAME msd_register_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/msd_register_test.py --mutation-check)
add_test(NAME msd_start_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/msd_start_test.py --mutation-check)
add_test(NAME usb_ports_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/usb_ports_boot_test.py)
add_test(NAME usb_disk_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/usb_disk_boot_test.py)
add_test(NAME pci_interrupt_program_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/pci_interrupt_program_test.sh)
add_test(NAME pci_msi_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/pci_msi_test.sh)
add_test(NAME rpi_loader_contract_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/rpi-loader/test_contract.py)
add_test(NAME rpi_loader_payload_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/rpi-loader/test_payload.py)
add_test(NAME rpi_loader_pe_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/rpi-loader/test_pe.py)
add_test(NAME rpi_loader_platform_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/rpi-loader/test_platform.py)
add_test(NAME rpi_loader_resources_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/rpi-loader/test_resources.py)
add_test(NAME rpi_loader_video_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/rpi-loader/test_video.py --mutation-check)
add_test(NAME rpi5_early_serial_config_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/rpi5_early_serial_config_test.py)
add_test(NAME scheduler_timeout_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/scheduler_timeout_test.py --mutation-check)
add_test(NAME futex_wake_timeout_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/futex_wake_timeout_test.py --mutation-check)
add_test(NAME scheduler_expedite_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/scheduler_expedite_test.py --mutation-check)
add_test(NAME txu_message_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/txu_message_test.py --mutation-check)
add_test(NAME thread_end_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/thread_end_test.py --mutation-check)
add_test(NAME thread_end_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/thread_end_boot_test.py)
add_test(NAME pagetouch_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/pagetouch_boot_test.py --mutation-check)
add_test(NAME useraccess_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/useraccess_boot_test.py --mutation-check)
add_test(NAME thread_create_flags_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/thread_create_flags_test.py --mutation-check)
add_test(NAME thread_flags_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/thread_flags_boot_test.py)
add_test(NAME driver_end_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/net/driver_end_boot_test.py)
add_test(NAME client_reader_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/client_reader_test.py --mutation-check)
add_test(NAME client_reader_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/client_reader_boot_test.py)
add_test(NAME ring_full_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/ring_full_boot_test.py)
add_test(NAME deadline_clock_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/deadline_clock_test.py --mutation-check)
add_test(NAME x86_gate_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_gate_test.py --mutation-check)
add_test(NAME x86_entry_flags_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_entry_flags_test.py --mutation-check)
add_test(NAME x86_timer_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_timer_test.py --mutation-check)
add_test(NAME x86_stack_depth_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_stack_depth_test.py --mutation-check)
add_test(NAME x86_smep_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_smep_boot_test.py --mutation-check)
add_test(NAME x86_user_copy_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_user_copy_test.py --mutation-check)
add_test(NAME x86_extended_state_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_extended_state_test.py --mutation-check)
add_test(NAME crashreport_boot_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/crashreport_boot_test.py --mutation-check)
add_test(NAME getcontext_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/getcontext_test.py --mutation-check)
add_test(NAME x86_no_execute_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_no_execute_test.py --mutation-check)
add_test(NAME x86_fault_stack_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_fault_stack_test.py --mutation-check)
add_test(NAME x86_zero_frame_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_zero_frame_test.py --mutation-check)
add_test(NAME x86_page_fault_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86_page_fault_test.py --mutation-check)
add_test(NAME kernel_registers_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/kernel_registers_test.py --mutation-check)
add_test(NAME time_sleep_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/time_sleep_test.py --mutation-check)
add_test(NAME semaphore_wait_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/semaphore_wait_test.py --mutation-check)
add_test(NAME c11_timed_wait_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/c11_timed_wait_test.py --mutation-check)
add_test(NAME sdtiming_report_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sdtiming_report_test.py --mutation-check)
add_test(NAME sdtiming_stats_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sdtiming_stats_test.py --mutation-check)
add_test(NAME sdtransfer_check_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/sdtransfer_check_test.py --mutation-check)
add_test(NAME served_setup_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/served_setup_test.py --mutation-check)
add_test(NAME processd_load_file_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/processd_load_file_test.py --mutation-check)
add_test(NAME libc_exit_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_exit_test.py --mutation-check)
add_test(NAME libc_malloc_unmap_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/libc_malloc_unmap_test.py --mutation-check)
add_test(NAME shm_device_persistent_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/shm_device_persistent_test.py)
add_test(NAME shm_device_walk_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/shm_device_walk_test.py)
add_test(NAME streambuffer_rollover_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/streambuffer_rollover_test.py)
add_test(NAME usb_controller_cleanup_test
        COMMAND bash ${CMAKE_SOURCE_DIR}/testing/usb_controller_cleanup_test.sh)
add_test(NAME uthreads_async_completion_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/uthreads_async_completion_test.py --mutation-check)
add_test(NAME virtio_dma_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/virtio_dma_test.py --mutation-check)
add_test(NAME virtio_transport_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/virtio_transport_test.py --mutation-check)
add_test(NAME x86_boot_resources_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/x86-boot/test_resources.py)

# These runners read a source tree that is not part of the repository. Give
# its path to register them, for example -DVALI_TEST_EDK2_SOURCE=<edk2 tree>.
# The ARM64 CPU transition probe only reads the MdePkg headers of EDK2.
set(VALI_TEST_EDK2_SOURCE "" CACHE PATH "EDK2 source tree for arm64_boot_transition_test")
if (VALI_TEST_EDK2_SOURCE)
    add_test(NAME arm64_boot_transition_test
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/arm64-boot/test_transition.py
                    --build ${CMAKE_CURRENT_BINARY_DIR}/arm64-transition
                    --edk2-source ${VALI_TEST_EDK2_SOURCE})
endif ()

# The scheduler TLS test builds PE fixtures with the Vali LLVM tools and needs
# the Vali LLVM source for the fixture mapper.
set(VALI_TEST_LLVM_SOURCE "" CACHE PATH "Vali LLVM source tree for scheduler_tls_test")
if (VALI_TEST_LLVM_SOURCE)
    if (DEFINED ENV{VALICC})
        set(VALI_TEST_LLVM_BIN "$ENV{VALICC}/bin")
    else ()
        set(VALI_TEST_LLVM_BIN "/usr/local/valicc/bin")
    endif ()
    add_test(NAME scheduler_tls_test
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/scheduler_tls_test.py
                    --bin ${VALI_TEST_LLVM_BIN} --llvm ${VALI_TEST_LLVM_SOURCE}
                    --out ${CMAKE_CURRENT_BINARY_DIR}/scheduler-tls --mutation-check)
endif ()
add_test(NAME pci_strings_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/pci_strings_test.py --mutation-check)
add_test(NAME driver_manifest_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/driver_manifest_test.py --mutation-check)
add_test(NAME controller_calls_test
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/testing/controller_calls_test.py --mutation-check)
