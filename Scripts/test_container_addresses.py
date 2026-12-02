#!/usr/bin/env python3
"""The Linux provider assigns container apps their addresses before they start."""
from pathlib import Path
import runpy
import subprocess
import unittest
from unittest.mock import patch

provider = runpy.run_path(str(Path(__file__).resolve().parents[1] / "Resources/outershell-container-provider"))
g = provider["assign_addresses"].__globals__
ID = "7c1d2e3f-4a5b-4c6d-8e9f-0a1b2c3d4e5f"


def app(name, external="", port=0, running=False):
    return {"serviceID": name, "frontendID": name + ":main", "socketPath": "/run/user/0/" + name,
            "externalSocketPath": external, "publishedPort": port, "isRunning": running}


class AddressTests(unittest.TestCase):
    def setUp(self):
        self.calls = []
        self.declared = "a.sh\nb.sh\nREADME\n"
        self.listings = []

        def container_exec(identifier, command, **options):
            self.calls.append(command)
            return subprocess.CompletedProcess(command, 0, self.declared if command[0] == "/bin/ls" else "", "")

        self.patch = patch.dict(g, container_exec=container_exec, load_configuration=lambda _: {},
                                app_snapshots=lambda *_: self.listings.pop(0))
        self.patch.start()

    def tearDown(self):
        self.patch.stop()

    def assigned(self):
        return {call[call.index("--frontend-id") + 1]: call[-1] for call in self.calls if "upsert" in call}

    def test_stopped_apps_get_the_address_they_will_have(self):
        relay = str(g["relay_path"](ID, "/run/user/0/a"))
        g["assign_addresses"](ID, [app("a"), app("b", port=6006), app("c", external="/old")])
        self.assertEqual(self.assigned(), {"a:main": relay, "b:main": "tcp://127.0.0.1:6006",
                                           "c:main": str(g["relay_path"](ID, "/run/user/0/c"))})

    def test_a_known_address_is_not_assigned_again(self):
        g["assign_addresses"](ID, [app("a", external=str(g["relay_path"](ID, "/run/user/0/a"))),
                                   app("b", external="tcp://127.0.0.1:1", port=1)])
        self.assertEqual(self.calls, [])

    def test_after_start_it_waits_for_the_apps_in_the_image(self):
        self.listings = [None, [app("a")], [app("a"), app("b")], AssertionError]
        with patch.object(g["time"], "sleep"):
            g["assign_addresses_after_start"](ID)
        self.assertEqual(set(self.assigned()), {"a:main", "b:main"})
        self.assertEqual(self.listings, [AssertionError])

    def test_the_address_is_assigned_before_an_app_starts(self):
        order = []
        self.listings = [[app("a"), app("b")]]
        with patch.dict(g, assign_addresses=lambda _, apps: order.append([value["serviceID"] for value in apps]),
                        container_ui_api_request=lambda *_: order.append("start") or (200, b"\x01" + bytes(11))):
            g["operation_control_app"]({"operation": "startApp", "workspaceID": ID, "serviceID": "a"})
            g["operation_control_app"]({"operation": "stopApp", "workspaceID": ID, "serviceID": "a"})
        self.assertEqual(order, [["a"], "start", "start"])


if __name__ == "__main__":
    unittest.main()
