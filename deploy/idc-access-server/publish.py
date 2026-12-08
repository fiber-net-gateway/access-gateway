#!/usr/bin/env python3
"""Publish one idc-access-server node's configuration to Nacos without a control plane.

Neither this repository's Console nor an external management console is
involved: the configuration comes from the node directory alone.

A node directory holds `node.json` (the Nacos channel and the project list) and
`routes/<project>.json` (one ProjectConf wire document per project). This tool
validates every document with the native validator, compares it with what Nacos
currently holds, and only writes when `--apply` is given.

Publication order and failure semantics follow the data plane's rules:

- routes are written before the project list, so a newly listed project never
  references a route that does not exist yet;
- every write is read back and compared, and the run stops at the first failure;
  resources written before it stay written (Nacos has no multi-resource
  transaction);
- the project list is written only when its set changes, and removing a project
  (which unloads it on every subscribed instance) additionally requires
  `--allow-remove`;
- a published document's version is always above the version already in Nacos:
  the data plane ignores a same-version candidate, so a forgotten version bump
  must not turn into a silently ignored update.

Nacos credentials come from NACOS_USERNAME / NACOS_PASSWORD and are never
written to disk or printed. A successful write and readback proves the content
is published, not that any instance activated it.
"""
from __future__ import annotations

import argparse
import base64
import difflib
import json
import os
import pathlib
import re
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request
from typing import Dict, List, NamedTuple, Optional, Sequence, Tuple

NODE_FILE = "node.json"
ROUTES_DIRECTORY = "routes"
NODE_NAME_PATTERN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9-]{0,62}$")
PROJECT_PATTERN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$")
PUBLIC_NAMESPACE = "public"
IDC_CONSOLE_GROUP = "IDC-HOST"
IDC_CONSOLE_PROJECTS_DATA_ID = re.compile(r"^ploto\.unified-access\.idc\.[^.]+\.projects$")
IDC_CONSOLE_ROUTE_PREFIX = "ploto.unified-access.idc.route."
# The data plane decodes `version` as a Java int.
MAX_VERSION = 2147483647
# idc-access-server serves plain HTTP only: any other host strategy either
# redirects to HTTPS or rejects the `idc` entry with 403 ENTRY_ERROR.
REQUIRED_HOST_STRATEGY = {"https": "S_NOT_MUST", "net": "S_CUSTOM"}
MAX_DIFF_LINES = 60
EXIT_FAILURE = 1
# Env keys that must equal the node manifest, and the listener posture every
# idc-access-server process must have.
ENV_CHANNEL_KEYS = {
    "ACCESS_SERVER_PROJECTS_DATA_ID": "projectsDataId",
    "ACCESS_SERVER_ROUTE_DATA_ID_PREFIX": "routeDataIdPrefix",
    "ACCESS_SERVER_ROUTE_GROUP": "group",
}
ENV_REQUIRED_VALUES = {
    "ACCESS_SERVER_TLS_ENABLED": "false",
    "ACCESS_SERVER_PLAIN_LISTEN_ENABLED": "true",
}


class PublishError(Exception):
    """A condition that must stop the run before or during publication."""


class Project(NamedTuple):
    name: str
    conf: dict
    source: pathlib.Path


class Resource(NamedTuple):
    data_id: str
    group: str
    config_type: str
    action: str  # create | update | skip
    content: str  # what will be published; empty when skipped
    version: Optional[int]  # version of a create or update
    previous: Optional[str]  # content held by Nacos now; None when absent
    note: str = ""


class Plan(NamedTuple):
    routes: List[Resource]
    projects_list: Resource
    removals: List[str]

    def pending(self) -> List[Resource]:
        """Resources to write, routes first and the project list last."""
        pending = [resource for resource in self.routes if resource.action != "skip"]
        if self.projects_list.action != "skip":
            pending.append(self.projects_list)
        return pending


def fail(message: str) -> None:
    raise PublishError(message)


def is_int(value: object) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


# --------------------------------------------------------------------------- node


def load_json_file(path: pathlib.Path, label: str) -> object:
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        fail(f"cannot read {label} {path}: {error.strerror}")
    except UnicodeDecodeError:
        fail(f"{label} {path} is not valid UTF-8")
    try:
        return json.loads(text)
    except ValueError as error:
        fail(f"{label} {path} is not valid JSON: {error}")


def require_string(mapping: dict, key: str, label: str) -> str:
    value = mapping.get(key)
    if not isinstance(value, str) or not value.strip():
        fail(f"{label}: {key!r} must be a non-empty string")
    return value.strip()


def load_node(node_dir: pathlib.Path) -> dict:
    path = node_dir / NODE_FILE
    node = load_json_file(path, "node manifest")
    if not isinstance(node, dict):
        fail(f"{path} must be a JSON object")
    label = str(path)
    name = require_string(node, "name", label)
    if not NODE_NAME_PATTERN.match(name):
        fail(f"{label}: 'name' must match {NODE_NAME_PATTERN.pattern}")
    group = require_string(node, "group", label)
    projects_data_id = require_string(node, "projectsDataId", label)
    route_prefix = require_string(node, "routeDataIdPrefix", label)
    if not route_prefix.endswith("."):
        fail(f"{label}: 'routeDataIdPrefix' must end with '.'")
    # The management console's IDC domain workflow owns its standard Data IDs: it
    # rewrites every per-cluster project list from its own tables and shares one
    # route Data ID per project across clusters. A node published by this tool
    # must stay out of both, or the next publish of that workflow overwrites its
    # configuration.
    if group == IDC_CONSOLE_GROUP:
        if IDC_CONSOLE_PROJECTS_DATA_ID.match(projects_data_id):
            fail(
                f"{label}: 'projectsDataId' {projects_data_id!r} is a per-cluster list of the "
                f"management console's IDC domain workflow; that workflow rewrites the list from "
                f"its own domain table and would drop these projects. Use a node-level Data ID "
                f"such as 'ploto.unified-access.idc.node.{name}.projects'."
            )
        if route_prefix == IDC_CONSOLE_ROUTE_PREFIX:
            fail(
                f"{label}: 'routeDataIdPrefix' {route_prefix!r} is shared by every domain of the "
                f"management console's IDC domain workflow; a domain with the same project name "
                f"would overwrite these routes. Use a node-level prefix such as "
                f"'ploto.unified-access.idc.node.{name}.route.'."
            )
    projects = node.get("projects")
    if not isinstance(projects, list) or not projects:
        fail(f"{label}: 'projects' must be a non-empty array")
    seen = set()
    for project in projects:
        if not isinstance(project, str) or not PROJECT_PATTERN.match(project):
            fail(f"{label}: invalid project name {project!r}")
        if project in seen:
            fail(f"{label}: project {project!r} is listed twice")
        seen.add(project)
    for optional in ("nacosUrl", "namespace"):
        if optional in node:
            require_string(node, optional, label)
    return node


# -------------------------------------------------------------------------- routes


def load_routes(node_dir: pathlib.Path, node: dict) -> List[Project]:
    routes_dir = node_dir / ROUTES_DIRECTORY
    if not routes_dir.is_dir():
        fail(f"{routes_dir} is not a directory")
    listed = set(node["projects"])
    present = {path.stem for path in routes_dir.glob("*.json")}
    missing = sorted(listed - present)
    if missing:
        fail(f"listed projects have no route document in {routes_dir}: {', '.join(missing)}")
    unlisted = sorted(present - listed)
    if unlisted:
        fail(
            f"route documents in {routes_dir} are not listed in {NODE_FILE}: "
            f"{', '.join(unlisted)}"
        )
    projects: List[Project] = []
    for name in node["projects"]:
        path = routes_dir / f"{name}.json"
        conf = load_json_file(path, "route document")
        if not isinstance(conf, dict):
            fail(f"{path} must be a JSON object")
        hosts = conf.get("host")
        if not isinstance(hosts, dict) or not hosts:
            fail(f"{path}: 'host' must be a non-empty object")
        for host, strategy in hosts.items():
            if not host.strip():
                fail(f"{path}: empty host pattern")
            if strategy != REQUIRED_HOST_STRATEGY:
                fail(
                    f"{path}: host {host!r} has strategy "
                    f"{json.dumps(strategy, sort_keys=True)}; idc-access-server requires "
                    f"{json.dumps(REQUIRED_HOST_STRATEGY, sort_keys=True)}"
                )
        if not isinstance(conf.get("routes"), list):
            fail(f"{path}: 'routes' must be an array")
        version = conf.get("version", 0)
        if not is_int(version) or not 0 <= version <= MAX_VERSION:
            fail(f"{path}: 'version' must be an integer in 0..{MAX_VERSION}")
        projects.append(Project(name=name, conf=conf, source=path))
    return projects


def check_host_ownership(projects: Sequence[Project]) -> None:
    # The data plane keeps one global Host tree: a later project declaring an
    # already owned Host pattern is rejected as a whole.
    owners: Dict[str, str] = {}
    for project in projects:
        for host in project.conf["host"]:
            normalized = host.rstrip(".").lower()
            if normalized in owners:
                fail(
                    f"host {host!r} is declared by both {owners[normalized]!r} and "
                    f"{project.name!r}"
                )
            owners[normalized] = project.name


def validate_with_native_validator(validator: pathlib.Path, project: Project) -> None:
    request = {
        "contractVersion": 1,
        "requestId": f"publish-{project.name}",
        "kind": "project_route",
        "project": project.name,
        "payloadBase64": base64.b64encode(
            json.dumps(project.conf, ensure_ascii=False).encode("utf-8")
        ).decode("ascii"),
    }
    try:
        completed = subprocess.run(
            [str(validator)],
            input=json.dumps(request).encode("utf-8"),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=60,
        )
    except OSError as error:
        fail(f"cannot run native validator {validator}: {error}")
    except subprocess.TimeoutExpired:
        fail(f"native validator {validator} timed out on project {project.name!r}")
    try:
        result = json.loads(completed.stdout.decode("utf-8", "replace"))
    except ValueError:
        detail = completed.stderr.decode("utf-8", "replace").strip()[:300]
        suffix = f": {detail}" if detail else ""
        fail(
            f"native validator produced no JSON result for project {project.name!r} "
            f"(exit {completed.returncode}){suffix}"
        )
    if completed.returncode == 0 and isinstance(result, dict) and result.get("valid") is True:
        return
    errors = result.get("errors") if isinstance(result, dict) else None
    if isinstance(errors, list) and errors:
        detail = "; ".join(
            "{} at {}: {}".format(
                error.get("code"), error.get("field"), error.get("message")
            )
            for error in errors
            if isinstance(error, dict)
        )
    else:
        detail = f"exit {completed.returncode}, valid={result.get('valid')!r}"
    fail(f"project {project.name!r} was rejected by the native validator: {detail}")


# -------------------------------------------------------------------------- Nacos


class NacosClient:
    def __init__(
        self, base_url: str, namespace: str, username: str, password: str, timeout: float
    ) -> None:
        self._base_url = base_url.rstrip("/")
        self._tenant = "" if namespace in ("", PUBLIC_NAMESPACE) else namespace
        self._username = username
        self._password = password
        self._timeout = timeout
        self._access_token = ""

    def _open(self, request: urllib.request.Request, label: str) -> bytes:
        # Nacos is reached directly: a proxy configured in the environment must
        # never see the token or the configuration.
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        try:
            with opener.open(request, timeout=self._timeout) as response:
                return response.read()
        except urllib.error.HTTPError as error:
            body = error.read(256).decode("utf-8", errors="replace").strip()
            raise PublishError(f"{label} returned HTTP {error.code}{': ' + body if body else ''}")
        except urllib.error.URLError as error:
            raise PublishError(f"{label} failed: {error.reason}") from None

    def login(self) -> None:
        if not self._username and not self._password:
            return
        if not self._username or not self._password:
            fail("NACOS_USERNAME and NACOS_PASSWORD must be set together")
        body = urllib.parse.urlencode(
            {"username": self._username, "password": self._password}
        ).encode("ascii")
        request = urllib.request.Request(
            f"{self._base_url}/v1/auth/users/login", data=body, method="POST"
        )
        payload = self._open(request, "Nacos login")
        try:
            token = json.loads(payload)["accessToken"]
        except (KeyError, TypeError, ValueError):
            fail("Nacos login response did not contain accessToken")
        if not isinstance(token, str) or not token:
            fail("Nacos login returned an empty accessToken")
        self._access_token = token

    def _fields(self) -> Dict[str, str]:
        fields = {"accessToken": self._access_token} if self._access_token else {}
        if self._tenant:
            fields["tenant"] = self._tenant
        return fields

    def get_config(self, data_id: str, group: str) -> Optional[str]:
        """Current content, or None when the Data ID does not exist."""
        query = urllib.parse.urlencode({"dataId": data_id, "group": group, **self._fields()})
        request = urllib.request.Request(f"{self._base_url}/v1/cs/configs?{query}", method="GET")
        try:
            return self._open(request, f"read {data_id!r}").decode("utf-8")
        except PublishError as error:
            if "returned HTTP 404" in str(error):
                return None
            raise

    def publish_config(self, data_id: str, group: str, content: str, config_type: str) -> None:
        body = urllib.parse.urlencode(
            {
                "dataId": data_id,
                "group": group,
                "content": content,
                "type": config_type,
                **self._fields(),
            }
        ).encode("utf-8")
        request = urllib.request.Request(
            f"{self._base_url}/v1/cs/configs", data=body, method="POST"
        )
        result = self._open(request, f"publish {data_id!r}")
        if result.strip().lower() != b"true":
            fail(f"publish {data_id!r} returned {result[:200]!r}")


# ---------------------------------------------------------------------------- plan


def without_version(conf: dict) -> dict:
    return {key: value for key, value in conf.items() if key != "version"}


def serialize(conf: dict) -> str:
    return json.dumps(conf, indent=2, ensure_ascii=False) + "\n"


def parse_current(data_id: str, current: Optional[str]) -> Optional[dict]:
    if current is None:
        return None
    try:
        parsed = json.loads(current)
    except ValueError:
        parsed = None
    if not isinstance(parsed, dict) or not is_int(parsed.get("version", 0)):
        fail(
            f"{data_id!r} holds a document this tool did not write (not a JSON object with an "
            f"integer version); inspect it in Nacos before publishing over it"
        )
    return parsed


def plan_route(project: Project, data_id: str, group: str, current_text: Optional[str]) -> Resource:
    current = parse_current(data_id, current_text)
    file_version = project.conf.get("version", 0)
    skipped = Resource(data_id, group, "JSON", "skip", "", None, current_text)
    if current is not None and without_version(project.conf) == without_version(current):
        note = ""
        if current.get("version") != file_version:
            note = (
                f"file version {file_version}, published version {current.get('version')}; "
                f"content is identical"
            )
        return skipped._replace(note=note)
    version = max(file_version, 1) if current is None else max(file_version, current["version"] + 1)
    if version > MAX_VERSION:
        fail(f"{project.source}: next version would exceed {MAX_VERSION}")
    note = ""
    if current is not None and version != file_version:
        note = (
            f"file version {file_version} is not above the published {current['version']}; "
            f"publishing as version {version}"
        )
    content = serialize({**project.conf, "version": version})
    return Resource(
        data_id, group, "JSON", "update" if current is not None else "create", content, version,
        current_text, note
    )


def split_projects(content: str) -> List[str]:
    return [item.strip() for item in content.split(";") if item.strip()]


def plan_projects_list(node: dict, current_text: Optional[str]) -> Tuple[Resource, List[str]]:
    data_id = node["projectsDataId"]
    skipped = Resource(data_id, node["group"], "TEXT", "skip", "", None, current_text)
    desired = list(node["projects"])
    if current_text is None:
        return skipped._replace(action="create", content=";".join(desired)), []
    current = split_projects(current_text)
    removals = sorted(set(current) - set(desired))
    if not removals and sorted(current) == sorted(desired):
        return skipped, []
    note = f"unloads {', '.join(removals)}" if removals else ""
    return skipped._replace(action="update", content=";".join(desired), note=note), removals


def build_plan(node: dict, projects: Sequence[Project], client: NacosClient) -> Plan:
    routes = []
    for project in projects:
        data_id = f"{node['routeDataIdPrefix']}{project.name}"
        current_text = client.get_config(data_id, node["group"])
        routes.append(plan_route(project, data_id, node["group"], current_text))
    current_list = client.get_config(node["projectsDataId"], node["group"])
    projects_list, removals = plan_projects_list(node, current_list)
    return Plan(routes=routes, projects_list=projects_list, removals=removals)


def print_plan(plan: Plan) -> None:
    for resource in plan.routes + [plan.projects_list]:
        line = f"[{resource.action:6s}] {resource.data_id}"
        if resource.action != "skip":
            line += f"  version={resource.version}" if resource.version is not None else ""
        if resource.note:
            line += f"  ({resource.note})"
        print(line)
        if resource.action == "update" and resource.previous is not None:
            diff = difflib.unified_diff(
                resource.previous.splitlines(),
                resource.content.splitlines(),
                fromfile=f"nacos/{resource.data_id}",
                tofile=f"file/{resource.data_id}",
                lineterm="",
                n=1,
            )
            for shown, diff_line in enumerate(diff):
                if shown >= MAX_DIFF_LINES:
                    print(f"         ... {MAX_DIFF_LINES} diff lines shown")
                    break
                print(f"         {diff_line}")


def apply_plan(plan: Plan, client: NacosClient) -> List[Resource]:
    """Writes the pending resources in order; stops at the first failure."""
    written: List[Resource] = []
    try:
        for resource in plan.pending():
            client.publish_config(
                resource.data_id, resource.group, resource.content, resource.config_type
            )
            readback = client.get_config(resource.data_id, resource.group)
            if readback != resource.content:
                fail(
                    f"readback of {resource.data_id!r} differs from the published content; "
                    f"inspect it in Nacos before retrying"
                )
            written.append(resource)
            version = f"  version={resource.version}" if resource.version is not None else ""
            print(f"published {resource.data_id}{version}  readback=identical")
    except PublishError:
        if written:
            names = ", ".join(resource.data_id for resource in written)
            print(f"stopped after publishing: {names}", file=sys.stderr)
            print(
                "those resources stay published; Nacos has no multi-resource rollback",
                file=sys.stderr,
            )
        raise
    return written


# --------------------------------------------------------------------------- main


def parse_args(argv: Sequence[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=(
            "Publish an idc-access-server node to Nacos (validates first; writes with --apply)."
        )
    )
    parser.add_argument(
        "--node",
        required=True,
        type=pathlib.Path,
        help="node directory holding node.json and routes/",
    )
    parser.add_argument(
        "--validator",
        type=pathlib.Path,
        default=None,
        help="access-gateway-validator binary (default: native/build/apps/ in this repository)",
    )
    parser.add_argument(
        "--env",
        type=pathlib.Path,
        default=None,
        help=(
            "instance env file to check against the node's Nacos channel "
            "(only the channel keys are compared; nothing is printed)"
        ),
    )
    parser.add_argument("--nacos-url", default=None, help="Nacos base URL (default: node.json)")
    parser.add_argument(
        "--namespace", default=None, help="Nacos namespace id (default: node.json or public)"
    )
    parser.add_argument(
        "--offline", action="store_true", help="validate the files only; do not contact Nacos"
    )
    parser.add_argument(
        "--apply", action="store_true", help="write the planned changes; nothing is written without it"
    )
    parser.add_argument(
        "--allow-remove",
        action="store_true",
        help="let the project list drop projects (unloads them on every subscribed instance)",
    )
    parser.add_argument(
        "--timeout", type=float, default=10.0, help="Nacos request timeout in seconds (default: 10)"
    )
    return parser.parse_args(argv)


def default_validator() -> pathlib.Path:
    repo_root = pathlib.Path(__file__).resolve().parents[2]
    return repo_root / "native" / "build" / "apps" / "access-gateway-validator"


def check_env_file(path: pathlib.Path, node: dict) -> None:
    """The instance must subscribe to the channel this tool publishes to."""
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError as error:
        fail(f"cannot read env file {path}: {error.strerror}")
    except UnicodeDecodeError:
        fail(f"env file {path} is not valid UTF-8")
    values: Dict[str, str] = {}
    for number, line in enumerate(lines, start=1):
        text = line.strip()
        if not text or text.startswith("#"):
            continue
        key, separator, value = text.partition("=")
        if not separator or not key.strip():
            fail(f"{path}:{number}: expected KEY=VALUE")
        values[key.strip()] = value.strip()
    for key, field in ENV_CHANNEL_KEYS.items():
        if values.get(key) != node[field]:
            fail(
                f"{path}: {key}={values.get(key)!r} does not match {NODE_FILE} "
                f"{field}={node[field]!r}; that instance subscribes to a different channel than "
                f"this tool publishes to"
            )
    for key, expected in ENV_REQUIRED_VALUES.items():
        if values.get(key) != expected:
            fail(
                f"{path}: {key} must be {expected} for idc-access-server, found "
                f"{values.get(key)!r}"
            )


def run(args: argparse.Namespace) -> int:
    node_dir = args.node.resolve()
    node = load_node(node_dir)
    if args.env is not None:
        check_env_file(args.env.resolve(), node)
        print(f"env file {args.env} subscribes to this node's channel")
    projects = load_routes(node_dir, node)
    check_host_ownership(projects)
    validator = args.validator or default_validator()
    if not validator.is_file():
        fail(
            f"native validator not found at {validator}; build it with "
            f"'npm run build:native-validator' or pass --validator"
        )
    for project in projects:
        validate_with_native_validator(validator, project)
    print(f"validated {len(projects)} project(s) with {validator}")
    if args.offline:
        print("offline: Nacos was not contacted")
        return 0

    nacos_url = args.nacos_url or node.get("nacosUrl")
    if not nacos_url:
        fail("no Nacos address: set 'nacosUrl' in node.json or pass --nacos-url")
    client = NacosClient(
        nacos_url,
        args.namespace or node.get("namespace") or PUBLIC_NAMESPACE,
        os.environ.get("NACOS_USERNAME", ""),
        os.environ.get("NACOS_PASSWORD", ""),
        args.timeout,
    )
    client.login()
    plan = build_plan(node, projects, client)
    print_plan(plan)
    if plan.removals and not args.allow_remove:
        fail(
            f"the project list would drop {', '.join(plan.removals)}; re-run with "
            f"--allow-remove to unload them on every subscribed instance"
        )
    if not plan.pending():
        print("up to date: nothing to publish")
        return 0
    if not args.apply:
        print("dry run: nothing was written; re-run with --apply to publish")
        return 0

    written = apply_plan(plan, client)
    print(f"published {len(written)} resource(s).")
    print(
        "A write and readback prove publication only; check the instance "
        "(access-serverctl status, /metrics, or activation evidence) for activation."
    )
    return 0


def main(argv: Sequence[str]) -> int:
    try:
        return run(parse_args(argv))
    except PublishError as error:
        # Keep the error after the already printed report when stdout is piped.
        sys.stdout.flush()
        print(f"error: {error}", file=sys.stderr)
        return EXIT_FAILURE


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
