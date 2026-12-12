/**
 * @file
 * @brief Embeds elk in a host program: one device from a static description, a Modbus TCP
 *        endpoint on a free loopback port, and a raw MBAP client in the same process.
 *
 * Only "elk.h" is included from the library. Exit status 0 means the register read back the
 * expected value.
 */
#include "elk.h"
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/** @brief Asks the kernel for a free loopback port (the port is reused right away). */
static uint16_t
free_port(void)
{
	struct sockaddr_in	addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t		len  = sizeof(addr);
	int			fd   = socket(AF_INET, SOCK_STREAM, 0);
	uint16_t		port = 0;

	if (fd < 0)
		return 0;
	if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0 &&
	    getsockname(fd, (struct sockaddr*)&addr, &len) == 0)
		port = ntohs(addr.sin_port);
	close(fd);
	return port;
}

static const elk_point_t POINTS[] = {
	{ .id.modbus.space = ELK_HOLDING, .id.modbus.address = 10, .type = ELK_TYPE_U16, .value.as_u16 = 1234,
	  .name = "holding-10", .readable = true },
};
static const char* const ENDPOINTS[] = { "demo-tcp" };

int
main(void)
{
	elk_t*	ctx = NULL;
	elk_device_t* dev      = NULL;
	elk_endpoint_t* endpoint   = NULL;
	elk_endpoint_options_t options = elk_endpoint_options_defaults();
	int		client    = -1;
	int		status    = 1;

	printf("elk %s\n", elk_version());
	options.id = ENDPOINTS[0];	/* the endpoint id is required: the device below must list it */
	options.port = free_port();
	const elk_device_options_t devices[] = {
		{
			.name = "embedded",
			.id = { .modbus = { .address = 1 } },
			.points = POINTS,
			.point_count = 1,
			.endpoints = ENDPOINTS,
			.endpoint_count = 1,
		},
	};
	const elk_options_t build = {
		.devices = devices,
		.device_count = 1,
		.endpoints = &options,
		.endpoint_count = 1,
	};

	if (elk_build(&ctx, &build) != ELK_OK)
	{
		fprintf(stderr, "build: %s\n", elk_last_error(NULL));
		return 1;
	}
	dev = elk_find_device(ctx, 1);
	endpoint = elk_endpoint_at(ctx, 0);
	if (!dev || !endpoint)
	{
		fprintf(stderr, "build: the device or endpoint is missing\n");
		goto done;
	}

	{
		struct sockaddr_in addr = {
			.sin_family      = AF_INET,
			.sin_port        = htons(options.port),
			.sin_addr.s_addr = htonl(INADDR_LOOPBACK),
		};
		/* MBAP: transaction 1, protocol 0, length 6, unit 1; FC 03, address 10, 1 register. */
		static const uint8_t request[] = { 0, 1, 0, 0, 0, 6, 1, 0x03, 0, 10, 0, 1 };
		uint8_t		reply[11];
		size_t		got = 0;

		client = socket(AF_INET, SOCK_STREAM, 0);
		if (client < 0 || connect(client, (struct sockaddr*)&addr, sizeof(addr)) != 0 ||
		    write(client, request, sizeof(request)) != (ssize_t)sizeof(request))
		{
			perror("client");
			goto done;
		}

		/* The host owns the loop: serve between client I/O, for up to ~2 s. */
		for (int i = 0; i < 2000 && got < sizeof(reply); i++)
		{
			struct pollfd pfd = { .fd = client, .events = POLLIN };

			if (elk_endpoint_step(endpoint, 1) != ELK_STEP_CONTINUE)
				break;
			if (poll(&pfd, 1, 0) > 0)
			{
				ssize_t n = read(client, reply + got, sizeof(reply) - got);

				if (n <= 0)
					break;
				got += (size_t)n;
			}
		}
		/* tid 1, length 5, unit 1, FC 03, 2 data bytes: 1234 = 0x04D2. */
		if (got != sizeof(reply) || reply[1] != 1 || reply[7] != 0x03 ||
		    reply[8] != 2 || reply[9] != 0x04 || reply[10] != 0xD2)
		{
			fprintf(stderr, "unexpected reply (%zu bytes)\n", got);
			goto done;
		}
	}

	/* The host can also read and change values directly. */
	{
		elk_value_t value = { 0 };

		if (elk_device_get_value(dev, ELK_HOLDING, 10, &value) != ELK_OK || value.value.as_u16 != 1234)
			goto done;
	}
	puts("read holding register 10 = 1234 over TCP");
	status = 0;

done:
	if (client >= 0)
		close(client);
	elk_remove_endpoint(endpoint);
	elk_destroy(ctx);
	return status;
}
