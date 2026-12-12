/**
 * @file
 * @brief Public C client API (include/elk.h, "Client"): function code encoding and reply
 *        checking over the client transport.
 */
#include "elk.h"
#include "util/rs485.h"
#include "client/client.h"
#include "modbus/bytes.h"
#include "modbus/mbap.h"
#include "modbus/mei_canopen.h"
#include "modbus/pdu.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

elk_client_options_t
elk_client_options_defaults(void)
{
	return (elk_client_options_t){
		.transport       = ELK_TRANSPORT_TCP,
		.address    = "127.0.0.1",
		.port       = 1502,
		.data_bits  = 8,
		.parity     = ELK_PARITY_NONE,
		.stop_bits  = 1,
		.timeout_ms = 1000,
		.tls_verify = true,
	};
}

elk_result_t
elk_client_open(const elk_client_options_t* options, elk_client_t** out)
{
	client_options_t o;

	*out = NULL;
	if (!options)
	{
		client_detached_errorf("options are required");
		return ELK_ERR_INVALID;
	}
	o.transport       = options->transport;
	o.address    = options->address;
	o.port       = options->port;
	o.path       = options->path;
	o.baud       = options->baud;
	o.data_bits  = options->data_bits;
	o.parity     = (parity_t)options->parity;
	o.stop_bits  = options->stop_bits;
	o.tls        = options->tls_enabled;
	o.timeout_ms = options->timeout_ms;
	o.retries    = options->retries;
	o.byte_timeout_ms = options->byte_timeout_ms;
	o.tls_ca_file     = options->tls_ca_file;
	o.tls_cert_file   = options->tls_cert_file;
	o.tls_key_file    = options->tls_key_file;
	o.tls_server_name = options->tls_server_name;
	o.tls_verify      = options->tls_verify;
	o.rs485           = rs485_from_public(&options->rs485);
	return client_new(&o, out);
}

void
elk_client_close(elk_client_t* client)
{
	client_free(client);
}

const char*
elk_client_last_error(const elk_client_t* client)
{
	return client_error(client);
}

uint8_t
elk_client_last_exception(const elk_client_t* client)
{
	return client_exception(client);
}

elk_result_t
elk_client_connect(elk_client_t* client)
{
	return client_connect(client);
}

/* Sends req and leaves the whole reply PDU (function code first) in reply. */
static inline elk_result_t
call(elk_client_t* client, u8 unit, const u8* req, u32 req_len, u8* reply, u32* reply_len)
{
	return client_request(client, unit, req, req_len, reply, MODBUS_MAX_PDU, reply_len);
}

/* Records the message on the client and returns `code`, so callers can `return fail(...)`:
 * ELK_ERR_INVALID for a malformed or out-of-range call, ELK_ERR_FRAME for a reply that does
 * not match the request or does not fit the caller's buffer. */
static elk_result_t __attribute__((format(printf, 3, 4)))
fail(elk_client_t* client, elk_result_t code, const char* fmt, ...)
{
	char		text[128];
	va_list		ap;

	va_start(ap, fmt);
	vsnprintf(text, sizeof(text), fmt, ap);
	va_end(ap);
	client_set_error(client, "%s", text);
	return code;
}

#define BAD_REPLY	"reply to function code 0x%02X does not match the request"

elk_result_t
elk_client_request(elk_client_t* client, elk_request_t* request)
{
	u8		req[MODBUS_MAX_PDU];
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	elk_result_t	err;

	if (request)
		request->reply_len = 0;
	if (!client ||
	    !request)
		return ELK_ERR_INVALID;
	if (request->function_code == 0 ||
	    request->function_code > 127 ||
	    request->data_len > sizeof(req) - 1 ||
	    (request->data_len && !request->data) ||
	    (request->reply_cap && !request->reply))
		return fail(client, ELK_ERR_INVALID, "a request needs a function code 1-127 and at most 252 data bytes");
	req[0] = request->function_code;
	if (request->data_len)
		memcpy(req + 1, request->data, request->data_len);
	err = call(client, request->unit, req, (u32)request->data_len + 1, pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	if (pdu_len == 0)
		return ELK_OK;	/* broadcast */
	if (pdu_len - 1 > request->reply_cap)
		return fail(client, ELK_ERR_FRAME, "reply of %u data bytes does not fit the %zu-byte buffer",
				 pdu_len - 1, request->reply_cap);
	if (pdu_len > 1)
		memcpy(request->reply, pdu + 1, pdu_len - 1);
	request->reply_len = pdu_len - 1;
	return ELK_OK;
}

static elk_result_t
read_bits(elk_client_t* client, u8 fc, u8 unit, u16 address, u16 count, u8* values)
{
	u8		req[5] = { fc };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	u32		bytes   = ((u32)count + 7) / 8;
	elk_result_t	err;

	if (!client)
		return ELK_ERR_INVALID;
	if (unit == 0 ||
	    !values ||
	    count < 1 ||
	    count > MB_MAX_READ_BITS)
		return fail(client, ELK_ERR_INVALID, "read 1-%d bits from a unit other than 0 into a buffer", MB_MAX_READ_BITS);
	put_be16(req + 1, address);
	put_be16(req + 3, count);
	err = call(client, unit, req, sizeof(req), pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	if (pdu_len != 2 + bytes || pdu[1] != bytes)
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, fc);
	for (u32 i = 0; i < count; i++)
		values[i] = (pdu[2 + i / 8] >> (i % 8)) & 1;
	return ELK_OK;
}

static elk_result_t
read_registers(elk_client_t* client, u8 fc, u8 unit, u16 address, u16 count, u16* values)
{
	u8		req[5] = { fc };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	elk_result_t	err;

	if (!client)
		return ELK_ERR_INVALID;
	if (unit == 0 ||
	    !values ||
	    count < 1 ||
	    count > MB_MAX_READ_REGISTERS)
		return fail(client, ELK_ERR_INVALID, "read 1-%d registers from a unit other than 0 into a buffer",
			      MB_MAX_READ_REGISTERS);
	put_be16(req + 1, address);
	put_be16(req + 3, count);
	err = call(client, unit, req, sizeof(req), pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	if (pdu_len != 2u + 2u * count || pdu[1] != 2 * count)
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, fc);
	for (u32 i = 0; i < count; i++)
		values[i] = get_be16(pdu + 2 + 2 * i);
	return ELK_OK;
}

elk_result_t
elk_client_read_coils(elk_client_t* client, uint8_t unit, uint16_t address, uint16_t count, uint8_t* values)
{
	return read_bits(client, FC_READ_COILS, unit, address, count, values);
}

elk_result_t
elk_client_read_discrete_inputs(elk_client_t* client, uint8_t unit, uint16_t address, uint16_t count,
				   uint8_t* values)
{
	return read_bits(client, FC_READ_DISCRETE_INPUTS, unit, address, count, values);
}

elk_result_t
elk_client_read_holding_registers(elk_client_t* client, uint8_t unit, uint16_t address, uint16_t count,
				     uint16_t* values)
{
	return read_registers(client, FC_READ_HOLDING_REGISTERS, unit, address, count, values);
}

elk_result_t
elk_client_read_input_registers(elk_client_t* client, uint8_t unit, uint16_t address, uint16_t count,
				   uint16_t* values)
{
	return read_registers(client, FC_READ_INPUT_REGISTERS, unit, address, count, values);
}

/* FC 05, 06, 15, 16, 21 and 22 echo the first echo_len request bytes. */
static elk_result_t
write_echo(elk_client_t* client, u8 unit, const u8* req, u32 req_len, u32 echo_len)
{
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	elk_result_t	err;

	if (!client)
		return ELK_ERR_INVALID;
	err = call(client, unit, req, req_len, pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	if (pdu_len != 0 && (pdu_len != echo_len || memcmp(pdu, req, echo_len) != 0))
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	return ELK_OK;
}

elk_result_t
elk_client_write_coil(elk_client_t* client, uint8_t unit, uint16_t address, bool on)
{
	u8 req[5] = { FC_WRITE_SINGLE_COIL };

	put_be16(req + 1, address);
	put_be16(req + 3, on ? 0xFF00 : 0x0000);
	return write_echo(client, unit, req, sizeof(req), sizeof(req));
}

elk_result_t
elk_client_write_register(elk_client_t* client, uint8_t unit, uint16_t address, uint16_t value)
{
	u8 req[5] = { FC_WRITE_SINGLE_REGISTER };

	put_be16(req + 1, address);
	put_be16(req + 3, value);
	return write_echo(client, unit, req, sizeof(req), sizeof(req));
}

elk_result_t
elk_client_mask_write_register(elk_client_t* client, uint8_t unit, uint16_t address, uint16_t and_mask,
				  uint16_t or_mask)
{
	u8 req[7] = { FC_MASK_WRITE_REGISTER };

	put_be16(req + 1, address);
	put_be16(req + 3, and_mask);
	put_be16(req + 5, or_mask);
	return write_echo(client, unit, req, sizeof(req), sizeof(req));
}

elk_result_t
elk_client_write_coils(elk_client_t* client, uint8_t unit, uint16_t address, uint16_t count,
			  const uint8_t* values)
{
	u8	req[6 + (MB_MAX_WRITE_BITS + 7) / 8] = { FC_WRITE_MULTIPLE_COILS };
	u32	bytes = ((u32)count + 7) / 8;

	if (!client)
		return ELK_ERR_INVALID;
	if (!values ||
	    count < 1 ||
	    count > MB_MAX_WRITE_BITS)
		return fail(client, ELK_ERR_INVALID, "write 1-%d coils from a buffer", MB_MAX_WRITE_BITS);
	put_be16(req + 1, address);
	put_be16(req + 3, count);
	req[5] = (u8)bytes;
	for (u32 i = 0; i < count; i++)
		if (values[i])
			req[6 + i / 8] |= (u8)(1u << (i % 8));
	return write_echo(client, unit, req, 6 + bytes, 5);
}

elk_result_t
elk_client_write_registers(elk_client_t* client, uint8_t unit, uint16_t address, uint16_t count,
			      const uint16_t* values)
{
	u8 req[6 + 2 * MB_MAX_WRITE_REGISTERS] = { FC_WRITE_MULTIPLE_REGISTERS };

	if (!client)
		return ELK_ERR_INVALID;
	if (!values ||
	    count < 1 ||
	    count > MB_MAX_WRITE_REGISTERS)
		return fail(client, ELK_ERR_INVALID, "write 1-%d registers from a buffer", MB_MAX_WRITE_REGISTERS);
	put_be16(req + 1, address);
	put_be16(req + 3, count);
	req[5] = (u8)(2 * count);
	for (u32 i = 0; i < count; i++)
		put_be16(req + 6 + 2 * i, values[i]);
	return write_echo(client, unit, req, 6 + 2u * count, 5);
}

elk_result_t
elk_client_read_write_registers(elk_client_t* client, uint8_t unit, uint16_t read_address,
				   uint16_t read_count, uint16_t* read_values, uint16_t write_address,
				   uint16_t write_count, const uint16_t* write_values)
{
	u8		req[10 + 2 * 121] = { FC_READ_WRITE_MULTIPLE_REGISTERS };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	elk_result_t	err;

	if (!client)
		return ELK_ERR_INVALID;
	if (unit == 0 ||
	    !read_values ||
	    !write_values ||
	    read_count < 1 ||
	    read_count > MB_MAX_READ_REGISTERS ||
	    write_count < 1 ||
	    write_count > 121)
		return fail(client, ELK_ERR_INVALID, "read 1-%d and write 1-121 registers, from a unit other than 0, with buffers",
			      MB_MAX_READ_REGISTERS);
	put_be16(req + 1, read_address);
	put_be16(req + 3, read_count);
	put_be16(req + 5, write_address);
	put_be16(req + 7, write_count);
	req[9] = (u8)(2 * write_count);
	for (u32 i = 0; i < write_count; i++)
		put_be16(req + 10 + 2 * i, write_values[i]);
	err = call(client, unit, req, 10 + 2u * write_count, pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	if (pdu_len != 2u + 2u * read_count || pdu[1] != 2 * read_count)
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	for (u32 i = 0; i < read_count; i++)
		read_values[i] = get_be16(pdu + 2 + 2 * i);
	return ELK_OK;
}

/* Walks `count` [id][length][value] objects at p; returns the bytes they take, or 0 when they do
 * not fit in `avail`; *last_id is the id of the last one. */
static u32
walk_objects(const u8* p, u32 avail, u32 count, u8* last_id)
{
	u32 used = 0;

	for (u32 i = 0; i < count; i++)
	{
		if (used + 2 > avail || used + 2 + p[used + 1] > avail)
			return 0;
		*last_id = p[used];
		used += 2u + p[used + 1];
	}
	return used;
}

elk_result_t
elk_client_read_device_identification(elk_client_t* client, uint8_t unit, uint8_t read_code,
					 uint8_t object_id, uint8_t* out, size_t cap, size_t* out_len,
					 uint8_t* conformity)
{
	size_t		total = 0;
	u8		level = 0;
	u8		next  = object_id;

	if (out_len)
		*out_len = 0;
	if (!client)
		return ELK_ERR_INVALID;
	if (unit == 0 ||
	    !out_len ||
	    (cap && !out) ||
	    read_code < 1 ||
	    read_code > 4)
		return fail(client, ELK_ERR_INVALID, "read the device identification (code 1-4) from a unit other than 0 with a length");

	/* Every round returns at least one object and there are at most 256. */
	for (u32 round = 0; round < 256; round++)
	{
		u8		req[4] = { FC_ENCAPSULATED_INTERFACE_TRANSPORT, MEI_TYPE_READ_DEVICE_ID, read_code, next };
		u8		pdu[MODBUS_MAX_PDU];
		u32		pdu_len = 0;
		u8		last_id = 0;
		u32		used;
		elk_result_t	err = call(client, unit, req, sizeof(req), pdu, &pdu_len);

		if (err != ELK_OK)
			return err;
		/* [2B][0E][code][conformity][more][next object][count] then the objects */
		if (pdu_len < 7 ||
		    pdu[1] != MEI_TYPE_READ_DEVICE_ID ||
		    pdu[2] != read_code ||
		    (pdu[4] != 0x00 && pdu[4] != 0xFF) ||
		    pdu[6] == 0)
			return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
		used = walk_objects(pdu + 7, pdu_len - 7, pdu[6], &last_id);
		if (used == 0 ||
		    used != pdu_len - 7 ||
		    (pdu[4] == 0xFF && (read_code == 4 || pdu[5] <= last_id)))
			return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
		if (total + used > cap)
			return fail(client, ELK_ERR_FRAME,
				    "the identification objects (%zu bytes) do not fit the %zu-byte buffer", total + used, cap);
		memcpy(out + total, pdu + 7, used);
		total += used;
		level  = pdu[3];
		if (pdu[4] == 0x00)
		{
			*out_len = total;
			if (conformity)
				*conformity = level;
			return ELK_OK;
		}
		next = pdu[5];
	}
	return fail(client, ELK_ERR_FRAME, BAD_REPLY, FC_ENCAPSULATED_INTERFACE_TRANSPORT);
}

elk_result_t
elk_client_read_exception_status(elk_client_t* client, uint8_t unit, uint8_t* status)
{
	static const u8	req[] = { FC_READ_EXCEPTION_STATUS };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	elk_result_t	err;

	if (!client)
		return ELK_ERR_INVALID;
	if (unit == 0 || !status)
		return fail(client, ELK_ERR_INVALID, "read the exception status of a unit other than 0 into a buffer");
	err = call(client, unit, req, sizeof(req), pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	if (pdu_len != 2)
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	*status = pdu[1];
	return ELK_OK;
}

elk_result_t
elk_client_diagnostics(elk_client_t* client, uint8_t unit, uint16_t sub_function, const uint8_t* data,
			  size_t data_len, uint8_t* out, size_t cap, size_t* out_len)
{
	u8		req[MODBUS_MAX_PDU] = { FC_DIAGNOSTICS };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	elk_result_t	err;

	if (out_len)
		*out_len = 0;
	if (!client)
		return ELK_ERR_INVALID;
	if (!out_len ||
	    (cap && !out) ||
	    data_len > sizeof(req) - 3 ||
	    (data_len && !data))
		return fail(client, ELK_ERR_INVALID, "send at most %zu data bytes with a reply length", sizeof(req) - 3);
	put_be16(req + 1, sub_function);
	if (data_len)
		memcpy(req + 3, data, data_len);
	err = call(client, unit, req, 3 + (u32)data_len, pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	if (pdu_len == 0)
		return ELK_OK;	/* broadcast */
	if (pdu_len < 3 ||
	    get_be16(pdu + 1) != sub_function ||
	    (sub_function != 0 && pdu_len != 5))
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	if (pdu_len - 3 > cap)
		return fail(client, ELK_ERR_FRAME, "reply of %u data bytes does not fit the %zu-byte buffer", pdu_len - 3, cap);
	if (pdu_len > 3)
		memcpy(out, pdu + 3, pdu_len - 3);
	*out_len = pdu_len - 3;
	return ELK_OK;
}

elk_result_t
elk_client_get_comm_event_counter(elk_client_t* client, uint8_t unit, uint16_t* status,
				     uint16_t* event_count)
{
	static const u8	req[] = { FC_GET_COM_EVENT_COUNTER };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	elk_result_t	err;

	if (!client)
		return ELK_ERR_INVALID;
	if (unit == 0 ||
	    !status ||
	    !event_count)
		return fail(client, ELK_ERR_INVALID, "read the event counter of a unit other than 0 into buffers");
	err = call(client, unit, req, sizeof(req), pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	if (pdu_len != 5)
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	*status      = get_be16(pdu + 1);
	*event_count = get_be16(pdu + 3);
	return ELK_OK;
}

elk_result_t
elk_client_get_comm_event_log(elk_client_t* client, uint8_t unit, uint16_t* status,
				 uint16_t* event_count, uint16_t* message_count, uint8_t* events,
				 size_t cap, size_t* events_len)
{
	static const u8	req[] = { FC_GET_COM_EVENT_LOG };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	elk_result_t	err;

	if (events_len)
		*events_len = 0;
	if (!client)
		return ELK_ERR_INVALID;
	if (unit == 0 ||
	    !status ||
	    !event_count ||
	    !message_count ||
	    !events_len ||
	    (cap && !events))
		return fail(client, ELK_ERR_INVALID, "read the event log of a unit other than 0 into buffers");
	err = call(client, unit, req, sizeof(req), pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	/* [0C][byte count][status 2][events 2][messages 2][event bytes, at most 64] */
	if (pdu_len < 8 ||
	    pdu[1] < 6 ||
	    pdu[1] > 6 + 64 ||
	    pdu_len != 2u + pdu[1])
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	if (pdu[1] - 6u > cap)
		return fail(client, ELK_ERR_FRAME, "the event log (%u bytes) does not fit the %zu-byte buffer", pdu[1] - 6u, cap);
	*status        = get_be16(pdu + 2);
	*event_count   = get_be16(pdu + 4);
	*message_count = get_be16(pdu + 6);
	if (pdu[1] > 6)
		memcpy(events, pdu + 8, pdu[1] - 6u);
	*events_len = pdu[1] - 6u;
	return ELK_OK;
}

elk_result_t
elk_client_report_server_id(elk_client_t* client, uint8_t unit, uint8_t* out, size_t cap, size_t* out_len)
{
	static const u8	req[] = { FC_REPORT_SERVER_ID };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	elk_result_t	err;

	if (out_len)
		*out_len = 0;
	if (!client)
		return ELK_ERR_INVALID;
	if (unit == 0 ||
	    !out_len ||
	    (cap && !out))
		return fail(client, ELK_ERR_INVALID, "read the server id of a unit other than 0 with a length");
	err = call(client, unit, req, sizeof(req), pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	if (pdu_len < 2 || pdu_len != 2u + pdu[1])
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	if (pdu[1] > cap)
		return fail(client, ELK_ERR_FRAME, "the server id report (%u bytes) does not fit the %zu-byte buffer", pdu[1], cap);
	if (pdu[1])
		memcpy(out, pdu + 2, pdu[1]);
	*out_len = pdu[1];
	return ELK_OK;
}

/* One sub-request of FC 14/15 must name a record range that exists in the protocol. */
static inline bool
file_record_valid(const elk_client_file_record_t* r)
{
	return r->file >= 1 &&
	       r->length >= 1 &&
	       (u32)r->record + r->length - 1 <= 9999 &&
	       r->values;
}

elk_result_t
elk_client_read_file_records(elk_client_t* client, uint8_t unit, const elk_client_file_record_t* records,
				size_t count)
{
	u8		req[2 + 7 * 35] = { FC_READ_FILE_RECORD };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	u32		used = 2;
	elk_result_t	err;

	if (!client)
		return ELK_ERR_INVALID;
	if (unit == 0 ||
	    !records ||
	    count < 1 ||
	    count > 35)
		return fail(client, ELK_ERR_INVALID, "read 1-35 file records from a unit other than 0");
	for (size_t i = 0; i < count; i++)
	{
		if (!file_record_valid(&records[i]))
			return fail(client, ELK_ERR_INVALID, "file record %zu: file 1-65535, records 0-9999, length 1 or more, a buffer", i);
		req[used] = FILE_RECORD_REFERENCE;
		put_be16(req + used + 1, records[i].file);
		put_be16(req + used + 3, records[i].record);
		put_be16(req + used + 5, records[i].length);
		used += 7;
	}
	req[1] = (u8)(used - 2);
	err = call(client, unit, req, used, pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	/* [14][data length] then per sub-request [1 + 2 x length][06][values] */
	if (pdu_len < 2 || pdu_len != 2u + pdu[1])
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	used = 2;
	for (size_t i = 0; i < count; i++)
	{
		u32 bytes = 2u * records[i].length;

		if (used + 2 + bytes > pdu_len ||
		    pdu[used] != 1 + bytes ||
		    pdu[used + 1] != FILE_RECORD_REFERENCE)
			return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
		for (u32 v = 0; v < records[i].length; v++)
			records[i].values[v] = get_be16(pdu + used + 2 + 2 * v);
		used += 2 + bytes;
	}
	if (used != pdu_len)
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	return ELK_OK;
}

elk_result_t
elk_client_write_file_records(elk_client_t* client, uint8_t unit, const elk_client_file_record_t* records,
				 size_t count)
{
	u8	req[MODBUS_MAX_PDU] = { FC_WRITE_FILE_RECORD };
	u32	used = 2;

	if (!client)
		return ELK_ERR_INVALID;
	if (!records || count < 1)
		return fail(client, ELK_ERR_INVALID, "write at least one file record");
	for (size_t i = 0; i < count; i++)
	{
		if (!file_record_valid(&records[i]))
			return fail(client, ELK_ERR_INVALID, "file record %zu: file 1-65535, records 0-9999, length 1 or more, a buffer", i);
		/* The request PDU holds 253 bytes: function code, byte count and at most 251 of records. */
		if (used + 7 + 2u * records[i].length > sizeof(req))
			return fail(client, ELK_ERR_INVALID, "the file records do not fit one request (251 bytes)");
		req[used] = FILE_RECORD_REFERENCE;
		put_be16(req + used + 1, records[i].file);
		put_be16(req + used + 3, records[i].record);
		put_be16(req + used + 5, records[i].length);
		for (u32 v = 0; v < records[i].length; v++)
			put_be16(req + used + 7 + 2 * v, records[i].values[v]);
		used += 7 + 2u * records[i].length;
	}
	req[1] = (u8)(used - 2);
	return write_echo(client, unit, req, used, used);
}

elk_result_t
elk_client_read_fifo(elk_client_t* client, uint8_t unit, uint16_t address, uint16_t* values, size_t cap,
			size_t* count)
{
	u8		req[3] = { FC_READ_FIFO_QUEUE };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	u32		n;
	elk_result_t	err;

	if (count)
		*count = 0;
	if (!client)
		return ELK_ERR_INVALID;
	if (unit == 0 ||
	    !count ||
	    (cap && !values))
		return fail(client, ELK_ERR_INVALID, "read a FIFO of a unit other than 0 with a count");
	put_be16(req + 1, address);
	err = call(client, unit, req, sizeof(req), pdu, &pdu_len);
	if (err != ELK_OK)
		return err;
	/* [18][byte count 2][FIFO count 2][values], 31 at most */
	if (pdu_len < 5)
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	n = get_be16(pdu + 3);
	if (n > 31 ||
	    get_be16(pdu + 1) != 2 + 2 * n ||
	    pdu_len != 5 + 2 * n)
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	if (n > cap)
		return fail(client, ELK_ERR_FRAME, "the FIFO holds %u values, more than the %zu-value buffer", n, cap);
	for (u32 i = 0; i < n; i++)
		values[i] = get_be16(pdu + 5 + 2 * i);
	*count = n;
	return ELK_OK;
}

elk_result_t
elk_client_canopen_request(elk_client_t* client, uint8_t unit, const uint8_t* request, size_t request_len,
			      uint8_t* reply, size_t cap, size_t* reply_len)
{
	u8		req[MODBUS_MAX_PDU] = { FC_ENCAPSULATED_INTERFACE_TRANSPORT, MEI_TYPE_CANOPEN };
	u8		pdu[MODBUS_MAX_PDU];
	u32		pdu_len = 0;
	elk_result_t	err;

	if (reply_len)
		*reply_len = 0;
	if (!client)
		return ELK_ERR_INVALID;
	if (!request ||
	    request_len < 1 ||
	    request_len > sizeof(req) - 2 ||
	    !reply_len ||
	    (cap && !reply))
		return fail(client, ELK_ERR_INVALID, "send 1-%zu request bytes with a reply length", sizeof(req) - 2);
	memcpy(req + 2, request, request_len);
	err = call(client, unit, req, 2 + (u32)request_len, pdu, &pdu_len);
	if (err == ELK_ERR_EXCEPTION &&
	    pdu_len >= 2 &&
	    pdu_len - 1 <= cap)
	{
		memcpy(reply, pdu + 1, pdu_len - 1);
		*reply_len = pdu_len - 1;
	}
	if (err != ELK_OK)
		return err;
	if (pdu_len == 0)
		return ELK_OK;	/* broadcast */
	/* [2B][0D][control][00][network id][node][index 2][subindex][start 2][count 2][data] */
	if (pdu_len < 12 ||
	    pdu[1] != MEI_TYPE_CANOPEN ||
	    pdu[2] != request[0])
		return fail(client, ELK_ERR_FRAME, BAD_REPLY, req[0]);
	if (pdu_len - 2 > cap)
		return fail(client, ELK_ERR_FRAME, "reply of %u bytes does not fit the %zu-byte buffer", pdu_len - 2, cap);
	memcpy(reply, pdu + 2, pdu_len - 2);
	*reply_len = pdu_len - 2;
	return ELK_OK;
}

/* The registers a point of this type takes on a server (a string: its length), or 0 for a type
 * that has no register encoding. */
static u32
point_registers(const elk_point_t* point)
{
	switch ((elk_value_type_t)((unsigned)point->type & ELK_TYPE_MASK))
	{
		case ELK_TYPE_U16:
		case ELK_TYPE_S16:	return 1;
		case ELK_TYPE_U32:
		case ELK_TYPE_S32:
		case ELK_TYPE_F32:	return 2;
		case ELK_TYPE_U64:
		case ELK_TYPE_S64:
		case ELK_TYPE_F64:	return 4;
		case ELK_TYPE_STRING:	return point->length >= 1 && point->length <= 123 ? point->length : 0;
		case ELK_TYPE_BOOL:
		default:		return 0;
	}
}

/* Checks the target of elk_client_read() and elk_client_write() and returns the registers of
 * its value (0 for a bit table, where one bit is the value), or -1 after recording why not. */
static int
point_target(elk_client_t* client, const elk_point_t* point, bool write)
{
	elk_space_t	space = point->id.modbus.space;
	u32		width = 0;

	if (space != ELK_COIL &&
	    space != ELK_DISCRETE &&
	    space != ELK_HOLDING &&
	    space != ELK_INPUT)
		return fail(client, ELK_ERR_INVALID, "the point has no Modbus table"), -1;
	if (write &&
	    (space == ELK_DISCRETE || space == ELK_INPUT))
		return fail(client, ELK_ERR_INVALID, "the discrete and input tables are read-only"), -1;
	if (point->id.modbus.address > 0xFFFF)
		return fail(client, ELK_ERR_INVALID, "the address %u is above 65535", point->id.modbus.address), -1;
	if (space == ELK_COIL ||
	    space == ELK_DISCRETE)
		return 0;
	width = point_registers(point);
	if (width == 0)
		return fail(client, ELK_ERR_INVALID, "the point's type has no register encoding "
			    "(or a string length outside 1-123)"), -1;
	if (point->id.modbus.address + width > 0x10000)
		return fail(client, ELK_ERR_INVALID, "the point runs past address 65535"), -1;
	return (int)width;
}

elk_result_t
elk_client_read(elk_client_t* client, uint8_t unit, const elk_point_t* point, elk_value_t* out)
{
	uint16_t	regs[123];
	uint8_t		bit = 0;
	elk_result_t	result = ELK_OK;
	int		width = 0;

	if (!client ||
	    !point ||
	    !out)
		return ELK_ERR_INVALID;
	width = point_target(client, point, false);
	if (width < 0)
		return ELK_ERR_INVALID;
	if (width == 0)
	{
		result = point->id.modbus.space == ELK_COIL ?
			 elk_client_read_coils(client, unit, (uint16_t)point->id.modbus.address, 1, &bit) :
			 elk_client_read_discrete_inputs(client, unit, (uint16_t)point->id.modbus.address, 1, &bit);
		if (result != ELK_OK)
			return result;
		memset(&out->value, 0, sizeof(out->value));
		out->type           = ELK_TYPE_BOOL;
		out->value.as_bool  = bit != 0;
		return ELK_OK;
	}
	result = point->id.modbus.space == ELK_HOLDING ?
		 elk_client_read_holding_registers(client, unit, (uint16_t)point->id.modbus.address, (uint16_t)width, regs) :
		 elk_client_read_input_registers(client, unit, (uint16_t)point->id.modbus.address, (uint16_t)width, regs);
	if (result != ELK_OK)
		return result;
	result = elk_registers_to_value(regs, (size_t)width, (elk_value_type_t)((unsigned)point->type & ELK_TYPE_MASK),
					   point->word_order, point->byte_order, out);
	if (result == ELK_ERR_NOMEM)
		return fail(client, ELK_ERR_INVALID, "the text buffer is too small (%d bytes hold any text)", 2 * width + 1);
	if (result != ELK_OK)
		return fail(client, result, "cannot decode the registers (a text needs a buffer in the value)");
	return ELK_OK;
}

elk_result_t
elk_client_write(elk_client_t* client, uint8_t unit, const elk_point_t* point, const elk_value_t* value)
{
	uint16_t	regs[123];
	size_t		count = 0;
	elk_result_t	result = ELK_OK;
	int		width = 0;

	if (!client ||
	    !point ||
	    !value)
		return ELK_ERR_INVALID;
	width = point_target(client, point, true);
	if (width < 0)
		return ELK_ERR_INVALID;
	if (width == 0)
	{
		if (value->type != ELK_TYPE_BOOL)
			return fail(client, ELK_ERR_INVALID, "a coil takes a bool value");
		return elk_client_write_coil(client, unit, (uint16_t)point->id.modbus.address, value->value.as_bool);
	}
	if (value->type != ((unsigned)point->type & ELK_TYPE_MASK))
		return fail(client, ELK_ERR_INVALID, "the value is not of the type of the point");
	count = (size_t)width;
	result = elk_value_to_registers(value, point->word_order, point->byte_order, regs, &count);
	if (result != ELK_OK)
		return fail(client, result, "cannot encode the value (text longer than 2 * length bytes?)");
	if (count == 1)
		return elk_client_write_register(client, unit, (uint16_t)point->id.modbus.address, regs[0]);
	return elk_client_write_registers(client, unit, (uint16_t)point->id.modbus.address, (uint16_t)count, regs);
}
