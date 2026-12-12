/* Prints "<struct>.<field> <offset> <size>" for the structs the Python package mirrors with ctypes.
 * `make python-tests` builds and runs it; test_layout compares the output with ctypes. */
#include "elk.h"
#include <stddef.h>
#include <stdio.h>

#define SIZE(T)		printf(#T " %zu\n", sizeof(T))
#define F(T, name)	printf(#T "." #name " %zu %zu\n", offsetof(T, name), sizeof(((T*)0)->name))

int
main(void)
{
	typedef elk_endpoint_options_t O;
	typedef elk_rs485_options_t RS;
	typedef elk_point_t P;
	typedef elk_protocol_ids_t PID;
	typedef elk_modbus_id_t MID;
	typedef elk_device_info_t I;
	typedef elk_access_t A;
	typedef elk_frame_t FR;
	typedef elk_action_t AC;
	typedef elk_connection_t CN;
	typedef elk_client_options_t CO;
	typedef elk_poll_fd_t PF;
	typedef elk_client_file_record_t CF;
	typedef elk_request_t RQ;
	typedef elk_fault_t FL;
	typedef elk_fault_target_t FT;
	typedef elk_custom_fault_t CU;
	typedef elk_remote_info_t RI;
	typedef elk_value_t VL;

	SIZE(O);
	F(O, transport); F(O, address); F(O, port); F(O, path); F(O, fd); F(O, seed);
	F(O, idle_timeout_ms); F(O, frame_gap_ms); F(O, baud); F(O, strict_t15);
	F(O, broadcast_execute); F(O, data_bits); F(O, parity); F(O, stop_bits); F(O, tls_enabled);
	F(O, tls_handshake_timeout_ms); F(O, tls_certificate); F(O, tls_private_key);
	F(O, tls_ca_certificate); F(O, tls_require_client_certificate); F(O, tls_min_version);
	F(O, tls_ciphers_1_2); F(O, tls_ciphersuites_1_3); F(O, http_address); F(O, http_port); F(O, http_control); F(O, http_ui); F(O, http_allowed_hosts); F(O, id); F(O, char_timing);
	SIZE(RS);
	F(RS, mode); F(RS, rts_active_low); F(RS, rts_delay_before_us); F(RS, rts_delay_after_us);
	F(RS, set_rts); F(RS, set_rts_user);
	F(O, rs485);
	F(O, faults);

	SIZE(P);
	F(P, id);
	SIZE(MID);
	F(MID, space); F(MID, address);
	SIZE(PID);
	F(PID, modbus); F(PID, mqtt);
	F(P, type); F(P, word_order); F(P, kind); F(P, value); F(P, value.as_u64); F(P, value.as_s64); F(P, value.as_f64);
	F(P, value.as_u32); F(P, value.as_s32); F(P, value.as_f32);
	F(P, value.as_u16); F(P, value.as_s16); F(P, value.as_bool); F(P, range); F(P, range.as_u64); F(P, range.as_s64); F(P, range.as_f64); F(P, range.as_u32);
	F(P, range.as_s32); F(P, range.as_f32); F(P, range.as_u16); F(P, range.as_s16); F(P, ramp);
	F(P, ramp.from); F(P, ramp.to); F(P, ramp.step); F(P, ramp.every_ms); F(P, ramp.mode);
	F(P, byte_order); F(P, length); F(P, text); F(P, read_only); F(P, clock_field); F(P, clock_utc); F(P, note); F(P, unit);
	F(P, sine); F(P, lag); F(P, noise); F(P, degradation);
	F(P, sine.offset); F(P, sine.amplitude); F(P, sine.period_ms); F(P, sine.phase_deg);
	F(P, lag.target_is_point); F(P, lag.target); F(P, lag.target_space); F(P, lag.target_address);
	F(P, lag.tau_ms); F(P, lag.has_initial); F(P, lag.initial); F(P, lag.gain); F(P, lag.offset);
	F(P, noise.amplitude); F(P, noise.every_ms); F(P, noise.gaussian);
	F(P, degradation.after_ms); F(P, degradation.drift_per_hour); F(P, degradation.noise_growth_per_hour);
	F(P, degradation.has_stuck); F(P, degradation.stuck_after_ms); F(P, degradation.has_fail);
	F(P, degradation.fail_after_ms);
	F(P, on_read); F(P, on_read_user); F(P, on_write); F(P, on_write_user);
	F(P, name); F(P, readable);

	SIZE(I);
	F(I, name); F(I, unit_id); F(I, any_unit); F(I, point_count); F(I, faults); F(I, function_count);
	F(I, functions); F(I, gateway); F(I, gateway_unit);
	F(I, faults[0].present); F(I, faults[0].scheduled); F(I, faults[0].percent);
	F(I, faults[0].delay_ms); F(I, faults[0].code);
	F(I, functions[0].name); F(I, functions[0].id);
	SIZE(A);
	F(A, kind); F(A, space); F(A, address); F(A, count); F(A, values); F(A, function_code);
	F(A, target); F(A, file); F(A, node); F(A, subindex); F(A, index); F(A, data); F(A, data_len);
	SIZE(FR);
	F(FR, direction); F(FR, transport); F(FR, peer); F(FR, data); F(FR, len); F(FR, capacity);
	SIZE(AC);
	F(AC, space); F(AC, address); F(AC, on_write); F(AC, name); F(AC, param_count); F(AC, params);
	F(AC, params[0].name); F(AC, params[0].is_bool); F(AC, params[0].flag); F(AC, params[0].number);
	SIZE(CN);
	F(CN, connected); F(CN, id); F(CN, transport); F(CN, peer); F(CN, reason);
	SIZE(CO);
	F(CO, transport); F(CO, address); F(CO, port); F(CO, path); F(CO, baud); F(CO, data_bits); F(CO, parity);
	F(CO, stop_bits); F(CO, tls_enabled); F(CO, timeout_ms); F(CO, retries);
	SIZE(PF);
	F(PF, fd); F(PF, events);
	F(CO, byte_timeout_ms); F(CO, tls_ca_file); F(CO, tls_cert_file); F(CO, tls_key_file);
	F(CO, tls_server_name); F(CO, tls_verify);
	F(CO, rs485);
	SIZE(CF);
	F(CF, file); F(CF, record); F(CF, length); F(CF, values);
	SIZE(RQ);
	F(RQ, unit); F(RQ, function_code); F(RQ, data); F(RQ, data_len); F(RQ, reply); F(RQ, reply_cap); F(RQ, reply_len);
	SIZE(FL);
	F(FL, percent); F(FL, delay_ms); F(FL, code); F(FL, mode); F(FL, schedule_count); F(FL, schedule);
	F(FL, schedule[0].after_ms); F(FL, schedule[0].count);
	printf("fault_steps %d\n", ELK_FAULT_MAX_STEPS);
	SIZE(FT);
	F(FT, kind); F(FT, point); F(FT, point.space); F(FT, point.address);
	SIZE(CU);
	F(CU, name); F(CU, percent); F(CU, every); F(CU, fire); F(CU, schedule_count); F(CU, schedule);
	F(CU, schedule[0].after_ms); F(CU, schedule[0].count); F(CU, fc_count); F(CU, fcs);
	F(CU, address_filter); F(CU, address_first); F(CU, address_last); F(CU, target); F(CU, fn); F(CU, user);
	printf("custom_fault_max %d %d %d\n", ELK_CUSTOM_FAULT_MAX, ELK_CUSTOM_FAULT_NAME_MAX,
	       ELK_CUSTOM_FAULT_MAX_FCS);
	SIZE(VL);
	F(VL, type); F(VL, value); F(VL, value.as_bool); F(VL, value.as_u64); F(VL, value.as_s64); F(VL, value.as_f64);
	F(VL, value.as_u32); F(VL, value.as_s32); F(VL, value.as_f32); F(VL, value.as_u16); F(VL, value.as_s16);
	F(VL, text); F(VL, text_size);
	SIZE(RI);
	F(RI, name); F(RI, endpoint); F(RI, unit_id); F(RI, ok); F(RI, has_replied); F(RI, age_ms); F(RI, sent);
	F(RI, replied); F(RI, failed); F(RI, dropped); F(RI, queued); F(RI, last_error);
	typedef elk_device_options_t DO;
	typedef elk_remote_options_t RO;
	typedef elk_options_t OP;
	typedef elk_function_t FC;
	typedef elk_function_ids_t FID;
	typedef elk_call_t CL;
	typedef elk_reply_t RP;
	SIZE(DO);
	F(DO, name); F(DO, id); F(DO, points); F(DO, point_count); F(DO, endpoints);
	F(DO, endpoint_count); F(DO, faults); F(DO, any_unit); F(DO, gateway);
	F(DO, gateway_unit); F(DO, functions); F(DO, function_count);
	F(DO, custom_faults); F(DO, custom_fault_count);
	F(DO, file_records); F(DO, file_record_count); F(DO, fifos); F(DO, fifo_count);
	F(DO, canopen_objects); F(DO, canopen_object_count); F(DO, device_id_objects);
	F(DO, device_id_object_count); F(DO, server_id_additional_data); F(DO, server_id_additional_data_len);
	F(DO, com_event_log); F(DO, com_event_log_count); F(DO, server_id); F(DO, has_run_indicator);
	F(DO, run_indicator); F(DO, exception_status); F(DO, com_status);
	typedef elk_id_object_t IO;
	typedef elk_file_record_t REC;
	typedef elk_fifo_t FI;
	typedef elk_canopen_object_t CAN;
	SIZE(IO); F(IO, id); F(IO, value);
	SIZE(REC); F(REC, file); F(REC, record); F(REC, count); F(REC, values);
	SIZE(FI); F(FI, address); F(FI, count); F(FI, values);
	SIZE(CAN); F(CAN, node); F(CAN, subindex); F(CAN, index); F(CAN, length); F(CAN, data);
	SIZE(FC);
	F(FC, name); F(FC, id); F(FC, fn); F(FC, user);
	SIZE(FID); F(FID, modbus);
	SIZE(CL); F(CL, kind); F(CL, function); F(CL, payload); F(CL, payload.modbus);
	F(CL, payload.modbus.unit_id); F(CL, payload.modbus.function_code); F(CL, payload.modbus.data);
	F(CL, payload.modbus.len);
	SIZE(RP); F(RP, kind); F(RP, code); F(RP, data); F(RP, cap); F(RP, len);
	SIZE(RO);
	F(RO, name); F(RO, options); F(RO, unit_id);
	SIZE(OP);
	F(OP, devices); F(OP, device_count); F(OP, endpoints); F(OP, endpoint_count);
	F(OP, remotes); F(OP, remote_count); F(OP, tui_ms);
	printf("faults_count %d\n", ELK_FAULT_KIND_COUNT);
	printf("space_count %d\n", ELK_SPACE_COUNT);
	return 0;
}
