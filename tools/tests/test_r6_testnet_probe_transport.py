"""Offline checks for the R6 Testnet GET transport."""

import io
import sys
import unittest
import urllib.error
import urllib.request
from email.message import Message
from http import HTTPStatus
from pathlib import Path
from unittest import mock
from urllib.response import addinfourl

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import r6_testnet_probe as r6


class TestTestnetGet(unittest.TestCase):
    def test_redirects_return_status_without_following_location_or_reading_body(self):
        for status in (301, 302, 303, 307, 308):
            for location in ("/other-path", "https://off-host.example.invalid/"):
                with self.subTest(status=status, location=location):
                    redirect = self.response(status, location=location)
                    headers = {"X-MBX-APIKEY": "offline-test-key"}
                    with mock.patch.object(urllib.request.HTTPSHandler, "https_open", return_value=redirect) as open_https:
                        self.assertEqual(r6.http_get("/api/v3/account", headers, 1), (status, ""))
                    open_https.assert_called_once()
                    self.assertEqual(open_https.call_args.args[0].host, r6.HOST)
                    self.assertTrue(redirect.closed)

    def test_preserves_successful_and_exchange_error_responses(self):
        for status, body in ((200, b'{"serverTime":123}'), (400, b'{"code":-2013}')):
            with (
                self.subTest(status=status),
                mock.patch.object(
                    urllib.request.HTTPSHandler, "https_open", return_value=self.response(status, body)
                ),
            ):
                self.assertEqual(r6.http_get("/api/v3/time", {}, 1), (status, body.decode()))

    def test_transport_error_detail_excludes_request_url(self):
        error = urllib.error.URLError(TimeoutError("private request detail"))
        with mock.patch.object(urllib.request.HTTPSHandler, "https_open", side_effect=error):
            code, detail = r6.http_get("/api/v3/account", {"X-MBX-APIKEY": "offline-test-key"}, 1)
        self.assertIsNone(code)
        self.assertEqual(detail, "URLError / TimeoutError")

    @staticmethod
    def response(status, body=b"private redirect body", *, location=None):
        headers = Message()
        if location is not None:
            headers["Location"] = location
        response = addinfourl(io.BytesIO(body), headers, r6.BASE, status)
        response.msg = HTTPStatus(status).phrase
        return response
