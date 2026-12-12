"""asyncio integration: Endpoint.serve()/running(), Context.serve_all() and AsyncClient."""
import asyncio
import inspect
import io
import socket
import threading
import time
import unittest
from contextlib import redirect_stderr

import elk
from elk import AsyncClient, Client, ModbusException, ElkError


def free_port(kind=socket.SOCK_STREAM):
    with socket.socket(socket.AF_INET, kind) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def port_is_free(port):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        # As the endpoint does: connections still in TIME_WAIT (BSD refuses a plain bind then) do not
        # count, a socket that is still listening does.
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            s.bind(("127.0.0.1", port))
        except OSError:
            return False
        return True


class AsyncTestCase(unittest.IsolatedAsyncioTestCase):
    def make_ctx(self, value=1234):
        ctx = elk.Context()
        self.addCleanup(ctx.close)
        dev = ctx.add_device(1, "async-test")
        dev.add_point("holding", 0, "u16", value)
        dev.add_point("holding", 1, "u16", 0)
        dev.add_point("coil", 0, "bool", 1)
        dev.add_endpoint("ep")
        return ctx, dev


class ServeTest(AsyncTestCase):
    async def test_serve_answers_an_async_client(self):
        ctx, _ = self.make_ctx()
        async with ctx.serve(port=0, id="ep").running() as endpoint:
            port = endpoint.port
            async with AsyncClient(port=port) as c:
                self.assertEqual(await c.read_holding_registers(0, 1), [1234])
                await c.write_register(1, 77)
                self.assertEqual(await c.read_holding_registers(0, 2), [1234, 77])
                await c.write_coil(0, False)
                self.assertEqual(await c.read_coils(0, 1), [False])
                await c.write("holding", 0, "u16", 4321, unit=1)
                self.assertEqual(await c.read("holding", 0, "u16", unit=1), 4321)
                with self.assertRaises(ModbusException) as raised:
                    await c.read_holding_registers(500, 1)
                self.assertEqual(raised.exception.code, 2)
        self.assertTrue(port_is_free(port))

    async def test_calls_are_serialized_and_gathered(self):
        ctx, _ = self.make_ctx()
        async with ctx.serve(port=0, id="ep").running() as endpoint:
            port = endpoint.port
            async with AsyncClient(port=port) as c:
                results = await asyncio.gather(*[c.read_holding_registers(0, 1) for _ in range(20)])
        self.assertEqual(results, [[1234]] * 20)

    async def test_loop_stays_responsive_while_serving(self):
        ctx, _ = self.make_ctx()
        ticks = 0
        async with ctx.serve(port=0, id="ep").running():
            end = time.monotonic() + 0.3
            while time.monotonic() < end:
                await asyncio.sleep(0.01)
                ticks += 1
        self.assertGreater(ticks, 10)

    async def test_two_servers_in_one_loop(self):
        ctx, dev = self.make_ctx()
        dev.add_endpoint("tcp")
        dev.add_endpoint("udp")
        tcp_port = ctx.serve(port=0, id="tcp").port
        udp_port = ctx.serve(transport="udp", port=0, id="udp").port
        task = asyncio.ensure_future(ctx.serve_all())
        try:
            async with AsyncClient(port=tcp_port) as a, AsyncClient(transport="udp", port=udp_port) as b:
                got = await asyncio.gather(a.read_holding_registers(0, 1), b.read_holding_registers(0, 1))
            self.assertEqual(got, [[1234], [1234]])
        finally:
            task.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await task
        ctx.close()
        self.assertTrue(port_is_free(tcp_port))

    async def test_two_contexts_in_one_loop(self):
        first, _ = self.make_ctx(1)
        second, _ = self.make_ctx(2)
        async with first.serve(port=0, id="ep").running() as e1, second.serve(port=0, id="ep").running() as e2:
            async with AsyncClient(port=e1.port) as a, AsyncClient(port=e2.port) as b:
                self.assertEqual(await a.read_holding_registers(0, 1), [1])
                self.assertEqual(await b.read_holding_registers(0, 1), [2])

    async def test_serve_all_ends_when_every_server_stopped(self):
        ctx, dev = self.make_ctx()
        dev.add_endpoint("ep-2")
        s1 = ctx.serve(port=0, id="ep")
        s2 = ctx.serve(port=0, id="ep-2")
        task = asyncio.ensure_future(ctx.serve_all())
        await asyncio.sleep(0.05)
        s1.stop()
        s2.stop()
        self.assertEqual(await asyncio.wait_for(task, 2), 0)

    async def test_serve_all_without_servers_keeps_stepping(self):
        ctx, _ = self.make_ctx()
        task = asyncio.ensure_future(ctx.serve_all())
        await asyncio.sleep(0.05)
        self.assertFalse(task.done())  # the devices of the context tick in the same loop
        task.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await task

    async def test_hook_runs_in_the_loop_thread(self):
        ctx, dev = self.make_ctx()
        threads = []
        dev.set_access_hook(lambda access: threads.append(threading.get_ident()))
        async with ctx.serve(port=0, id="ep").running() as endpoint:
            port = endpoint.port
            async with AsyncClient(port=port) as c:
                await c.read_holding_registers(0, 1)
        self.assertEqual(threads, [threading.get_ident()])

    async def test_hook_can_refresh_the_value_it_serves(self):
        ctx, dev = self.make_ctx()
        dev.set_access_hook(lambda access: dev.set_value("holding", 0, 4321))
        async with ctx.serve(port=0, id="ep").running() as endpoint:
            port = endpoint.port
            async with AsyncClient(port=port) as c:
                self.assertEqual(await c.read_holding_registers(0, 1), [4321])

    async def test_hook_exception_is_answered_and_serving_goes_on(self):
        ctx, dev = self.make_ctx()
        calls = []

        def hook(access):
            calls.append(access)
            if len(calls) == 1:
                raise RuntimeError("boom")

        dev.set_access_hook(hook)
        errors = io.StringIO()
        async with ctx.serve(port=0, id="ep").running() as endpoint:
            port = endpoint.port
            async with AsyncClient(port=port) as c:
                with redirect_stderr(errors):
                    with self.assertRaises(ModbusException) as raised:
                        await c.read_holding_registers(0, 1)
                self.assertEqual(raised.exception.code, 4)
                self.assertEqual(await c.read_holding_registers(0, 1), [1234])
        self.assertIn("boom", errors.getvalue())

    async def test_point_callback_runs_in_the_loop_thread(self):
        ctx, dev = self.make_ctx()
        threads = []
        dev.add_point("holding", 2, "u16", 0, on_read=lambda access: threads.append(threading.get_ident()))
        async with ctx.serve(port=0, id="ep").running() as endpoint:
            port = endpoint.port
            async with AsyncClient(port=port) as c:
                await c.read_holding_registers(2, 1)
        self.assertEqual(threads, [threading.get_ident()])

    async def test_point_callback_can_refresh_the_value_it_serves(self):
        ctx, dev = self.make_ctx()
        dev.add_point("holding", 2, "u16", 0, on_read=lambda access: dev.set_value("holding", 2, 4321))
        async with ctx.serve(port=0, id="ep").running() as endpoint:
            port = endpoint.port
            async with AsyncClient(port=port) as c:
                self.assertEqual(await c.read_holding_registers(2, 1), [4321])

    async def test_point_callback_exception_is_printed_and_serving_goes_on(self):
        ctx, dev = self.make_ctx()
        calls = []

        def hook(access):
            calls.append(access)
            if len(calls) == 1:
                raise RuntimeError("boom")

        dev.add_point("holding", 2, "u16", 1234, on_read=hook)
        errors = io.StringIO()
        async with ctx.serve(port=0, id="ep").running() as endpoint:
            port = endpoint.port
            async with AsyncClient(port=port) as c:
                with redirect_stderr(errors):
                    self.assertEqual(await c.read_holding_registers(2, 1), [1234])
                    self.assertEqual(await c.read_holding_registers(2, 1), [1234])
        self.assertIn("boom", errors.getvalue())
        self.assertEqual(len(calls), 2)

    async def test_cancellation_stops_the_server_and_frees_the_port(self):
        ctx, _ = self.make_ctx()
        endpoint = ctx.serve(port=0, id="ep")
        port = endpoint.port
        task = asyncio.ensure_future(endpoint.serve())
        async with AsyncClient(port=port) as c:
            self.assertEqual(await c.read_holding_registers(0, 1), [1234])
            task.cancel()
            with self.assertRaises(asyncio.CancelledError):
                await task
            with self.assertRaises(ElkError):
                await c.read_holding_registers(0, 1)
        self.assertEqual(endpoint.step(0), 1)  # the stop was seen
        endpoint.close()
        self.assertTrue(port_is_free(port))

    async def test_stop_ends_serve_at_once(self):
        ctx, _ = self.make_ctx()
        endpoint = ctx.serve(port=0, id="ep")
        task = asyncio.ensure_future(endpoint.serve())
        await asyncio.sleep(0.05)
        started = time.monotonic()
        endpoint.stop()
        self.assertEqual(await asyncio.wait_for(task, 3), 0)
        self.assertLess(time.monotonic() - started, 0.5)

    async def test_stop_from_another_thread(self):
        ctx, _ = self.make_ctx()
        endpoint = ctx.serve(port=0, id="ep")
        task = asyncio.ensure_future(endpoint.serve())
        await asyncio.sleep(0.05)
        threading.Thread(target=endpoint.stop).start()
        self.assertEqual(await asyncio.wait_for(task, 3), 0)

    async def test_hook_may_stop_the_server(self):
        ctx, dev = self.make_ctx()
        endpoint = ctx.serve(port=0, id="ep")
        port = endpoint.port
        dev.set_written_hook(lambda access: endpoint.stop())
        task = asyncio.ensure_future(endpoint.serve())
        async with AsyncClient(port=port, timeout_ms=200) as c:
            with self.assertRaises(ElkError):  # the stop wins over the reply
                await c.write_register(1, 5)
        self.assertEqual(await asyncio.wait_for(task, 3), 0)

    async def test_a_server_cannot_run_twice(self):
        ctx, dev = self.make_ctx()
        dev.add_endpoint("ep-2")
        endpoint = ctx.serve(port=0, id="ep")
        task = asyncio.ensure_future(endpoint.serve())
        await asyncio.sleep(0.02)
        with self.assertRaises(ElkError):
            await endpoint.serve()
        with self.assertRaises(ElkError):
            endpoint.start()
        with self.assertRaises(ElkError):
            await ctx.serve_all()
        endpoint.stop()
        await task
        threaded = ctx.serve(port=0, id="ep-2").start()
        with self.assertRaises(ElkError):
            await threaded.serve()
        threaded.stop()

    async def test_closed_server_raises(self):
        ctx, _ = self.make_ctx()
        endpoint = ctx.serve(port=0, id="ep")
        endpoint.close()
        with self.assertRaises(ElkError):
            await endpoint.serve()

    async def test_http_endpoint_is_served_in_the_loop(self):
        ctx, _ = self.make_ctx()
        async with ctx.serve(port=0, id="ep", http_address="127.0.0.1", http_port=0).running() as endpoint:
            reader, writer = await asyncio.open_connection("127.0.0.1", endpoint.http_port)
            writer.write(b"GET /healthz HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
            await writer.drain()
            body = await asyncio.wait_for(reader.read(), 2)
            writer.close()
        self.assertTrue(body.startswith(b"HTTP/1.1 200"), body)

    async def test_fallback_without_add_reader(self):
        ctx, _ = self.make_ctx()
        loop = asyncio.get_running_loop()

        def unsupported(*args):
            raise NotImplementedError

        loop.add_reader = unsupported
        loop.add_writer = unsupported
        async with ctx.serve(port=0, id="ep").running(poll_interval=0.002) as endpoint:
            port = endpoint.port
            async with AsyncClient(port=port) as c:
                self.assertEqual(await c.read_holding_registers(0, 1), [1234])


class RemainingCallsTest(AsyncTestCase):
    async def test_remaining_calls(self):
        ctx = elk.Context()
        self.addCleanup(ctx.close)
        dev = ctx.add_device(1)
        dev.add_point("holding", 0, "u16", 5)
        dev.add_fifo(100, [1, 2, 3])
        dev.add_file_record(1, 0, [10, 11])
        dev.add_endpoint("ep")
        async with ctx.serve(port=0, id="ep").running() as endpoint:
            port = endpoint.port
            async with AsyncClient(port=port, byte_timeout_ms=100) as c:
                self.assertEqual(await c.read_exception_status(), 0)
                self.assertEqual(await c.read_fifo(100), [1, 2, 3])
                self.assertEqual(await c.read_file_records([(1, 0, 2)]), [[10, 11]])
                self.assertEqual((await c.read_device_identification(4, 0)).objects, {0: b"elk"})
                self.assertEqual(await c.diagnostics(0, b"\x12\x34"), b"\x12\x34")


class ThreadedServerTest(AsyncTestCase):
    async def test_async_client_talks_to_a_threaded_server(self):
        ctx, _ = self.make_ctx()
        endpoint = ctx.serve(port=0, id="ep").start()
        port = endpoint.port
        self.addCleanup(endpoint.close)
        async with AsyncClient(port=port) as c:
            self.assertEqual(await c.read_holding_registers(0, 1), [1234])
            await c.write_registers(0, [5, 6])
            self.assertEqual(await c.read_holding_registers(0, 2), [5, 6])

    async def test_async_client_errors(self):
        c = AsyncClient(port=free_port(), timeout_ms=200)
        with self.assertRaises(ElkError) as raised:
            await c.read_holding_registers(0, 1)
        self.assertEqual(raised.exception.status, elk.Status.IO)
        await c.close()
        await c.close()
        with self.assertRaises(ElkError):
            await c.read_holding_registers(0, 1)

    async def test_unit_and_request(self):
        ctx, _ = self.make_ctx()
        endpoint = ctx.serve(port=0, id="ep").start()
        port = endpoint.port
        self.addCleanup(endpoint.close)
        async with AsyncClient(port=port, unit=9) as c:
            with self.assertRaises(ModbusException) as raised:
                await c.read_holding_registers(0, 1)  # no device with unit 9
            self.assertEqual(raised.exception.code, 11)
            self.assertEqual(await c.read_holding_registers(0, 1, unit=1), [1234])
            self.assertEqual(await c.request(3, b"\x00\x00\x00\x01", unit=1), b"\x02\x04\xd2")
            self.assertIn(0, (await c.read_device_identification(unit=1)).objects)


class MirrorTest(unittest.TestCase):
    def test_async_client_has_every_method_of_client(self):
        def public(cls):
            return {n for n, v in inspect.getmembers(cls) if not n.startswith("_") and callable(v)}

        self.assertEqual(public(Client), public(AsyncClient))
        for name in public(Client):
            sync = getattr(Client, name)
            twin = getattr(AsyncClient, name)
            self.assertTrue(inspect.iscoroutinefunction(twin), name)
            self.assertEqual(list(inspect.signature(sync).parameters),
                             list(inspect.signature(twin).parameters), name)
        self.assertEqual(list(inspect.signature(Client.__init__).parameters),
                         list(inspect.signature(AsyncClient.__init__).parameters))


if __name__ == "__main__":
    unittest.main()
