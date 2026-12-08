#!/usr/bin/env python3
"""Unit tests for the planning and validation rules of publish.py.

Run from the repository root:

    python3 -m unittest discover -s deploy/idc-access-server -p "test_*.py"

No Nacos and no native validator are contacted: these tests cover the rules that
decide what would be written.
"""
from __future__ import annotations

import json
import pathlib
import tempfile
import unittest

import publish

STRATEGY = {"https": "S_NOT_MUST", "net": "S_CUSTOM"}
GROUP = "IDC-HOST"
ROUTE_PREFIX = "ploto.unified-access.idc.node.test.route."
PROJECTS_DATA_ID = "ploto.unified-access.idc.node.test.projects"
PROXY_ROUTE = {
    "path": "/*",
    "type": "PROXY",
    "service": "example",
    "cluster": "default",
    "proxy_headers": {"Host": "${$header.host}"},
}


def route_conf(version: int, extra_route=None) -> dict:
    routes = [dict(PROXY_ROUTE)]
    if extra_route is not None:
        routes.append(extra_route)
    return {"version": version, "host": {"a.example.com": dict(STRATEGY)}, "routes": routes}


def project(conf: dict, name: str = "alpha") -> publish.Project:
    return publish.Project(name=name, conf=conf, source=pathlib.Path(f"routes/{name}.json"))


class RoutePlanTest(unittest.TestCase):
    def test_first_publish_uses_at_least_version_one(self):
        resource = publish.plan_route(project(route_conf(0)), "d", GROUP, None)
        self.assertEqual((resource.action, resource.version), ("create", 1))

    def test_stale_file_version_is_raised_above_the_published_one(self):
        # The data plane ignores a same-version candidate, so version 1 edited
        # without a bump must still be published as 2.
        current = json.dumps(route_conf(1))
        resource = publish.plan_route(
            project(route_conf(1, {"path": "/x", "type": "RESPONSE", "status": 200})), "d", GROUP,
            current,
        )
        self.assertEqual((resource.action, resource.version), ("update", 2))
        self.assertEqual(json.loads(resource.content)["version"], 2)
        self.assertIn("not above the published 1", resource.note)

    def test_file_version_above_the_published_one_is_kept(self):
        current = json.dumps(route_conf(4))
        resource = publish.plan_route(
            project(route_conf(9, {"path": "/x", "type": "RESPONSE", "status": 200})), "d", GROUP,
            current,
        )
        self.assertEqual((resource.action, resource.version), ("update", 9))
        self.assertEqual(resource.note, "")

    def test_identical_content_is_skipped_whatever_the_versions_are(self):
        current = json.dumps(route_conf(7))
        resource = publish.plan_route(project(route_conf(1)), "d", GROUP, current)
        self.assertEqual(resource.action, "skip")
        self.assertIn("published version 7", resource.note)

    def test_version_cannot_exceed_the_java_int_range(self):
        current = json.dumps(route_conf(publish.MAX_VERSION))
        edited = route_conf(1, {"path": "/x", "type": "RESPONSE", "status": 200})
        with self.assertRaisesRegex(publish.PublishError, "next version would exceed"):
            publish.plan_route(project(edited), "d", GROUP, current)


class ProjectsListPlanTest(unittest.TestCase):
    NODE = {"projectsDataId": PROJECTS_DATA_ID, "group": GROUP, "projects": ["alpha", "beta"]}

    def test_missing_list_is_created(self):
        resource, removals = publish.plan_projects_list(self.NODE, None)
        self.assertEqual((resource.action, resource.content, removals), ("create", "alpha;beta", []))

    def test_order_alone_does_not_republish(self):
        resource, removals = publish.plan_projects_list(self.NODE, "beta;alpha")
        self.assertEqual((resource.action, removals), ("skip", []))

    def test_new_project_updates_the_list(self):
        resource, removals = publish.plan_projects_list(self.NODE, "alpha")
        self.assertEqual((resource.action, removals), ("update", []))
        self.assertEqual(resource.content, "alpha;beta")

    def test_dropped_project_is_reported(self):
        resource, removals = publish.plan_projects_list(self.NODE, "alpha;beta;gamma")
        self.assertEqual((resource.action, removals), ("update", ["gamma"]))
        self.assertIn("unloads gamma", resource.note)


class NodeLoadingTest(unittest.TestCase):
    def setUp(self) -> None:
        self._temporary = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self._temporary.name)
        (self.root / "routes").mkdir()
        self.write_node(["alpha"])

    def tearDown(self) -> None:
        self._temporary.cleanup()

    @staticmethod
    def channel(**overrides) -> dict:
        channel = {
            "name": "test",
            "group": GROUP,
            "projectsDataId": PROJECTS_DATA_ID,
            "routeDataIdPrefix": ROUTE_PREFIX,
        }
        channel.update(overrides)
        return channel

    def write_node(self, projects: list, **overrides) -> None:
        manifest = self.channel(**overrides)
        manifest["projects"] = projects
        (self.root / "node.json").write_text(json.dumps(manifest), encoding="utf-8")

    def write_route(self, name: str, conf: object) -> None:
        (self.root / "routes" / f"{name}.json").write_text(json.dumps(conf), encoding="utf-8")

    def load(self) -> list:
        node = publish.load_node(self.root)
        projects = publish.load_routes(self.root, node)
        publish.check_host_ownership(projects)
        return projects

    def test_dotted_node_data_ids_are_accepted(self):
        self.write_route("alpha", route_conf(1))
        self.assertEqual([project.name for project in self.load()], ["alpha"])

    def test_console_per_cluster_list_is_rejected(self):
        self.write_node(["alpha"], projectsDataId="ploto.unified-access.idc.cluster1.projects")
        with self.assertRaisesRegex(publish.PublishError, "rewrites the list"):
            publish.load_node(self.root)

    def test_console_route_prefix_is_rejected(self):
        self.write_node(["alpha"], routeDataIdPrefix="ploto.unified-access.idc.route.")
        with self.assertRaisesRegex(
            publish.PublishError, "shared by every domain of the management console"
        ):
            publish.load_node(self.root)

    def test_console_names_are_allowed_outside_the_console_group(self):
        # Another group is never written by that workflow.
        self.write_node(
            ["alpha"],
            group="ACCESS-NODES",
            projectsDataId="ploto.unified-access.idc.cluster1.projects",
            routeDataIdPrefix="ploto.unified-access.idc.route.",
        )
        publish.load_node(self.root)

    def test_listed_project_without_route_document_is_rejected(self):
        with self.assertRaisesRegex(publish.PublishError, "have no route document in .*: alpha"):
            self.load()

    def test_unlisted_route_document_is_rejected(self):
        self.write_route("alpha", route_conf(1))
        self.write_route("beta", route_conf(1, {"path": "/x", "type": "RESPONSE", "status": 200}))
        beta = route_conf(1)
        beta["host"] = {"b.example.com": dict(STRATEGY)}
        self.write_route("beta", beta)
        with self.assertRaisesRegex(publish.PublishError, "not listed in node.json: beta"):
            self.load()

    def test_host_owned_by_two_projects_is_rejected(self):
        self.write_route("alpha", route_conf(1))
        self.write_route("beta", route_conf(1))
        self.write_node(["alpha", "beta"])
        with self.assertRaisesRegex(publish.PublishError, "declared by both 'alpha' and 'beta'"):
            self.load()

    def test_non_plain_http_strategy_is_rejected(self):
        conf = route_conf(1)
        conf["host"]["a.example.com"] = {"https": "S_301", "net": "S_VDI"}
        self.write_route("alpha", conf)
        with self.assertRaisesRegex(publish.PublishError, "requires"):
            self.load()

    def test_non_integer_version_is_rejected(self):
        self.write_route("alpha", route_conf("1"))
        with self.assertRaisesRegex(publish.PublishError, "'version' must be an integer"):
            self.load()


class CurrentContentTest(unittest.TestCase):
    def test_unparseable_current_document_is_not_overwritten(self):
        with self.assertRaisesRegex(publish.PublishError, "inspect it in Nacos"):
            publish.parse_current("d", "not json")

    def test_document_without_integer_version_is_not_overwritten(self):
        with self.assertRaisesRegex(publish.PublishError, "inspect it in Nacos"):
            publish.parse_current("d", '{"version": "3", "host": {}}')


class EnvCheckTest(unittest.TestCase):
    NODE = {
        "projectsDataId": PROJECTS_DATA_ID,
        "routeDataIdPrefix": ROUTE_PREFIX,
        "group": GROUP,
    }

    def setUp(self) -> None:
        self._temporary = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self._temporary.name)

    def write_env(self, **overrides) -> pathlib.Path:
        values = {
            "ACCESS_SERVER_PROJECTS_DATA_ID": PROJECTS_DATA_ID,
            "ACCESS_SERVER_ROUTE_DATA_ID_PREFIX": ROUTE_PREFIX,
            "ACCESS_SERVER_ROUTE_GROUP": GROUP,
            "ACCESS_SERVER_TLS_ENABLED": "false",
            "ACCESS_SERVER_PLAIN_LISTEN_ENABLED": "true",
        }
        values.update(overrides)
        path = self.root / "instance.env"
        lines = ["# comment", ""]
        lines += [f"{key}={value}" for key, value in values.items() if value is not None]
        path.write_text("\n".join(lines) + "\n", encoding="utf-8")
        return path

    def test_matching_env_is_accepted(self):
        publish.check_env_file(self.write_env(), self.NODE)

    def test_other_channel_is_rejected(self):
        env = self.write_env(ACCESS_SERVER_ROUTE_DATA_ID_PREFIX="ploto.unified-access.idc.route.")
        with self.assertRaisesRegex(publish.PublishError, "subscribes to a different channel"):
            publish.check_env_file(env, self.NODE)

    def test_missing_channel_key_is_rejected(self):
        with self.assertRaisesRegex(publish.PublishError, "subscribes to a different channel"):
            publish.check_env_file(self.write_env(ACCESS_SERVER_ROUTE_GROUP=None), self.NODE)

    def test_tls_listener_is_rejected(self):
        env = self.write_env(ACCESS_SERVER_TLS_ENABLED="true")
        with self.assertRaisesRegex(publish.PublishError, "TLS_ENABLED must be false"):
            publish.check_env_file(env, self.NODE)


if __name__ == "__main__":
    unittest.main()
