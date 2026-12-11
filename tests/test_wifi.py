import unittest
from unittest import mock

from dashboard import wifi
from tests.test_dashboard_server import DashboardCase

LIST = (
    "no:Cafe\\:Net:40:WPA2\n"
    "yes:Home:72:WPA2\n"
    "no:Home:80:WPA2\n"
    "no::55:WPA2\n"
    "no:Guest:30:--\n"
)


class ParseTests(unittest.TestCase):
    def test_orders_active_first_dedupes_drops_hidden_and_unescapes(self):
        nets = wifi.parse_networks(LIST)
        self.assertEqual([n["ssid"] for n in nets], ["Home", "Cafe:Net", "Guest"])
        self.assertTrue(nets[0]["active"])
        self.assertEqual(nets[0]["signal"], 72)  # the active entry wins over a stronger twin
        self.assertFalse(nets[2]["secure"])


class ConnectTests(unittest.TestCase):
    def test_rejects_bad_input_without_running_nmcli(self):
        with mock.patch.object(wifi, "_nmcli") as run:
            for ssid, pw in (("", "password1"), ("x" * 33, "password1"), ("Home", "short")):
                with self.assertRaises(wifi.WifiError):
                    wifi.connect(ssid, pw)
            run.assert_not_called()

    def test_passes_args_as_a_list(self):
        with mock.patch.object(wifi, "_nmcli", return_value="ok\n") as run:
            self.assertEqual(wifi.connect("Home", "hunter2hunter2"), "ok")
            self.assertEqual(run.call_args.args[:5], ("dev", "wifi", "connect", "Home", "password"))

    def test_missing_nmcli_is_reported_not_faked(self):
        with mock.patch.object(wifi.shutil, "which", return_value=None):
            info = wifi.read_wifi()
        self.assertFalse(info["available"])
        self.assertIn("nmcli", info["error"])


class WifiPageTests(DashboardCase):
    def test_requires_login(self):
        self.assertEqual(self.client.get("/wifi").status_code, 302)

    def test_page_shows_current_network(self):
        self.login()
        info = {"available": True, "error": None, "ip": "10.0.0.5/24", "networks": [],
                "current": {"ssid": "Home", "signal": 72, "secure": True, "active": True}}
        with mock.patch.object(wifi, "read_wifi", return_value=info):
            resp = self.client.get("/wifi")
        self.assertIn(b"Connected to <strong>Home</strong>", resp.data)

    def test_failed_connect_shows_error(self):
        self.login()
        info = {"available": True, "error": None, "ip": None, "networks": [], "current": None}
        with mock.patch.object(wifi, "read_wifi", return_value=info), \
             mock.patch.object(wifi, "connect", side_effect=wifi.WifiError("Secrets were required")):
            resp = self.client.post("/wifi/connect", data={
                "ssid": "Home", "password": "x", "csrf_token": self.csrf()})
        self.assertEqual(resp.status_code, 400)
        self.assertIn(b"Secrets were required", resp.data)

    def test_connect_without_csrf_is_rejected(self):
        self.login()
        self.assertEqual(self.client.post("/wifi/connect", data={"ssid": "Home"}).status_code, 400)


if __name__ == "__main__":
    unittest.main()
