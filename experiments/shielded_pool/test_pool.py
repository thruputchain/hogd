import hashlib
import unittest
from unittest.mock import patch

import pool


class PublicationTest(unittest.TestCase):
    def test_backlog_timeout_and_competing_publisher(self):
        payments = [i.to_bytes(2, "little") for i in range(34)]
        history = [(1, packet) for packet in payments]
        ids = [hashlib.sha256(packet).digest() for packet in payments]
        pending = pool.pending_payments(history)
        first_seen = {}
        batch = pool.due_batch(pending, first_seen, 100, 5)
        self.assertEqual(batch, b"".join(sorted(ids[:32])))
        # Another publisher consumes the first batch. Refresh from chain.
        pending = pool.pending_payments(history + [(2, batch)])
        self.assertIsNone(pool.due_batch(pending, first_seen, 104, 5))
        self.assertEqual(pool.due_batch(pending, first_seen, 105, 5),
                         b"".join(sorted(ids[32:])))

    def test_chunk_crosses_page_and_empty_continuation(self):
        def page(last, data, cursor):
            tag = bytes([1, last]) + bytes(30)
            event = {"address": pool.POOL, "topics": [tag.hex()], "data": data}
            return {"events": [{"transactionHash": "tx", "event": event}],
                    "oldestIndexedBlockHeight": "0", "nextCursor": cursor}

        pages = [page(0, "ab", "0x12"),
                 {"events": [], "oldestIndexedBlockHeight": "0", "nextCursor": "0x34"},
                 page(1, "cd", None)]
        with patch.object(pool, "rpc", side_effect=pages):
            self.assertEqual(list(pool.records("url")), [(1, bytes.fromhex("abcd"))])
        with patch.object(pool, "rpc", return_value=page(0, "ab", None)):
            with self.assertRaisesRegex(ValueError, "incomplete"):
                list(pool.records("url"))
