#  Licensed to the Apache Software Foundation (ASF) under one
#  or more contributor license agreements.  See the NOTICE file
#  distributed with this work for additional information
#  regarding copyright ownership.  The ASF licenses this file
#  to you under the Apache License, Version 2.0 (the
#  "License"); you may not use this file except in compliance
#  with the License.  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.

from pathlib import Path
import re
import textwrap

import pytest

from tools.uranium.services import ATS, ATSFactory, CommandResult

VERIFY_PLUGIN__PLUGINS = (
    "missing_ts_plugin_init.so",
    "conf_remap_stripped.so",
    "ssl_hook_test.so",
    "missing_mangled_definition.so",
)


def configure_ats(ats_factory: ATSFactory) -> ATS:
    """Create a runroot containing every plugin used by verification cases.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    ats = ats_factory.create("ts")
    for plugin in VERIFY_PLUGIN__PLUGINS:
        ats.copy_custom_plugin(f"{{AtsTestPluginsDir}}/{plugin}")
    return ats


def verify(plugin: str | None, *, return_code: int, diagnostic: str, _ats: ATS, _command: str) -> CommandResult:
    """Run one verification command and check its result.

    :param _ats: Test-local ats configured by the test.
    :param _command: Test-local command configured by the test.
    :param plugin: Plugin used by this test step.
    :param return_code: Expected process exit status.
    :param diagnostic: Diagnostic used by this test step.
    """

    argument = _command
    if plugin is not None:
        path = Path(plugin) if plugin.startswith("/") else _ats.run_directory / "plugin" / plugin
        argument += f" {path}"
    result = _ats.run("traffic_server", "-C", argument)
    assert result.returncode == return_code, result.output
    assert re.search(diagnostic, result.stderr), result.output
    return result


def test_verify_global_plugin(ats_factory: ATSFactory) -> None:
    """The global-plugin verifier accepts only loadable global plugins.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """
    command = "verify_global_plugin"
    _ats = configure_ats(ats_factory)

    _ats.start()
    verify(None, return_code=1, diagnostic=r"requires a plugin SO file path argument", _ats=_ats, _command=command)
    verify("/this/file/does/not/exist.so", return_code=1, diagnostic=r"No such file or directory", _ats=_ats, _command=command)
    verify(
        "missing_ts_plugin_init.so", return_code=1, diagnostic=r"unable to find TSPluginInit function", _ats=_ats, _command=command
    )
    verify("conf_remap_stripped.so", return_code=1, diagnostic=r"unable to find TSPluginInit function", _ats=_ats, _command=command)
    verify("ssl_hook_test.so", return_code=0, diagnostic=r"verifying plugin .* Success", _ats=_ats, _command=command)
    verify("missing_mangled_definition.so", return_code=1, diagnostic=r"unable to load", _ats=_ats, _command=command)


def test_verify_remap_plugin(ats_factory: ATSFactory) -> None:
    """The remap-plugin verifier accepts only plugins with the remap API.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """
    command = "verify_remap_plugin"
    _ats = configure_ats(ats_factory)

    _ats.start()
    verify(None, return_code=1, diagnostic=r"requires a plugin SO file path argument", _ats=_ats, _command=command)
    verify("/this/file/does/not/exist.so", return_code=1, diagnostic=r"No such file or directory", _ats=_ats, _command=command)
    verify(
        "missing_ts_plugin_init.so", return_code=1, diagnostic=r"missing required function TSRemapInit", _ats=_ats, _command=command
    )
    verify("ssl_hook_test.so", return_code=1, diagnostic=r"missing required function TSRemapInit", _ats=_ats, _command=command)
    verify("conf_remap_stripped.so", return_code=0, diagnostic=r"verifying plugin .* Success", _ats=_ats, _command=command)


# Each plugin.yaml cannot be loaded, with the error each one logs.
VERIFY_BAD_PLUGIN_YAML = {
    "scalar_entry": ("plugins:\n  - libfoo.so\n", r"plugin entry #1"),
    # The first value is the empty list, so the check would load nothing and pass.
    "repeated_plugins_key": ("plugins: []\nplugins:\n  - path: xdebug.so\n", r"'plugins' key repeated at line 2"),
}


@pytest.mark.parametrize("content,error", VERIFY_BAD_PLUGIN_YAML.values(), ids=VERIFY_BAD_PLUGIN_YAML.keys())
def test_verify_config_reports_bad_plugin_yaml(ats_factory: ATSFactory, content: str, error: str) -> None:
    """verify_config reports a plugin.yaml that cannot be loaded, then goes on to check the rest.

    :param ats_factory: Factory for isolated Traffic Server instances.
    :param content: The plugin.yaml document under test.
    :param error: Pattern for the error logged after "plugin.yaml: ".
    """

    _ats = ats_factory.create("ts")
    _ats.allow_errors(r"plugin\.yaml: " + error)
    _ats.start()
    # Written after start, which this plugin.yaml would stop.
    (_ats.config_directory / "plugin.yaml").write_text(content)
    result = _ats.run("traffic_server", "-C", "verify_config")
    # Under ASAN, LeakSanitizer replaces the exit status, so check the status the command prints.
    assert "ERROR: Failed to load plugins, exitStatus 4" in result.stderr, result.output
    assert re.search(r"loaded remap\.config", result.stderr), result.output
    diags = _ats.diags_log.read_text(errors="replace")
    assert re.search(r"ERROR: plugin\.yaml: " + error, diags), diags
    assert "EMERGENCY" not in result.output + diags, result.output + diags


def test_verify_config_leaves_running_inline_config(ats_factory: ATSFactory) -> None:
    """verify_config writes inline config files of its own, not the ones a running server uses.

    The running server's plugins were started with the files in the config
    directory, and a plugin that rereads its file on a reload would otherwise
    pick up text that was only meant to be checked.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    running = "cond %{SEND_RESPONSE_HDR_HOOK}\n  set-header X-Running yes\n"
    # header_rewrite logs an error naming the file it read for an unknown condition.
    checked = "cond %{NO_SUCH_CONDITION}\n  set-header X-Checked yes\n"
    _ats = ats_factory.create("ts")
    _ats.write_config_file(
        "plugin.yaml", "plugins:\n  - path: header_rewrite.so\n    config: |\n" + textwrap.indent(running, "      ")
    )
    _ats.start()
    live = _ats.config_directory / ".header_rewrite_inline_1.conf"
    assert live.read_text() == running

    (_ats.config_directory / "plugin.yaml").write_text(
        "plugins:\n  - path: header_rewrite.so\n    config: |\n" + textwrap.indent(checked, "      ")
    )
    # The check logs to a file of its own, so the FATAL line header_rewrite
    # logs on the invalid config does not fail the running server's diags.log check.
    check_log = _ats.diags_log.with_name("verify_config_diags.log")
    result = _ats.run_shell(f"PROXY_CONFIG_DIAGS_LOGFILE_FILENAME={check_log.name} exec traffic_server -C verify_config")

    # The check gave header_rewrite the new text, from a file of its own in the config directory.
    diags = result.output + (check_log.read_text(errors="replace") if check_log.exists() else "")
    assert result.returncode != 0, diags
    match = re.search(r"ERROR: \[header_rewrite\] .*?(/[^\s',]*/\.header_rewrite_inline_1\.check\.[^\s',/]+\.conf)", diags)
    assert match, diags
    assert Path(match.group(1)).parent == _ats.config_directory, match.group(0)
    # It left the running server's file alone and removed its own.
    assert live.read_text() == running
    assert sorted(p.name for p in _ats.config_directory.glob(".*_inline_*")) == [live.name]


def test_verify_config_inline_config_relative_path(ats_factory: ATSFactory) -> None:
    """verify_config resolves a path relative to an inline config file as startup does.

    header_rewrite's set-body-from-file reads a relative path from the
    directory of the rule file, which for an inline config is the config
    directory, so a check must write its file there too.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    rules = 'cond %{SEND_RESPONSE_HDR_HOOK}\n  set-body-from-file errors/body.txt "text/plain"\n'
    _ats = ats_factory.create("ts")
    _ats.write_config_file("errors/body.txt", "relative body\n")
    _ats.write_config_file(
        "plugin.yaml", "plugins:\n  - path: header_rewrite.so\n    config: |\n" + textwrap.indent(rules, "      ")
    )
    _ats.start()
    # Startup found the body file.
    assert "[header_rewrite]" not in _ats.diags_log.read_text(errors="replace")

    result = _ats.run("traffic_server", "-C", "verify_config")
    assert "INFO: Successfully loaded plugins" in result.stderr, result.output
    diags = _ats.diags_log.read_text(errors="replace")
    # header_rewrite logs an error, rather than failing to load, for a body file it cannot read.
    assert "[header_rewrite]" not in result.output + diags, result.output + diags
    assert sorted(p.name for p in _ats.config_directory.glob(".*_inline_*")) == [".header_rewrite_inline_1.conf"]


def test_verify_config_unloadable_plugin_with_inline_config(ats_factory: ATSFactory) -> None:
    """verify_config reports a plugin that cannot load, and removes the inline config file it wrote for it.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    _ats = configure_ats(ats_factory)
    _ats.allow_errors(r"plugin\.yaml failed to load")
    _ats.allow_errors(r"unable to find TSPluginInit function in ")
    _ats.start()
    plugin = _ats.run_directory / "plugin" / "missing_ts_plugin_init.so"
    # Written after start, which this plugin.yaml would stop.
    (_ats.config_directory / "plugin.yaml").write_text(f"plugins:\n  - path: {plugin}\n    config: |\n      unused\n")
    result = _ats.run("traffic_server", "-C", "verify_config")

    # Under ASAN, LeakSanitizer replaces the exit status, so check the status the command prints.
    assert "ERROR: Failed to load plugins, exitStatus 4" in result.stderr, result.output
    diags = _ats.diags_log.read_text(errors="replace")
    assert re.search(r"ERROR: unable to find TSPluginInit function in \S*missing_ts_plugin_init\.so", diags), diags
    assert re.search(r"ERROR: plugin\.yaml failed to load", diags), diags
    assert "EMERGENCY" not in result.output + diags, result.output + diags
    assert list(_ats.config_directory.glob(".*.check.*")) == []


def test_verify_config_fatal_in_plugin_init_removes_inline_config(ats_factory: ATSFactory) -> None:
    """A plugin's Fatal() during verify_config still removes the check's inline config file.

    Fatal() ends the process with _exit(), which skips the code that removes
    the file when loading is done.

    :param ats_factory: Factory for isolated Traffic Server instances.
    """

    _ats = ats_factory.create("ts")
    _ats.copy_custom_plugin("{AtsTestPluginsDir}/fatal_plugin_init.so")
    _ats.start()
    plugin = _ats.run_directory / "plugin" / "fatal_plugin_init.so"
    # Written after start, which this plugin.yaml would stop.
    (_ats.config_directory / "plugin.yaml").write_text(f"plugins:\n  - path: {plugin}\n    config: |\n      unused\n")
    # The check logs to a file of its own, so the FATAL line it is expected to
    # log does not fail the running server's diags.log check.
    check_log = _ats.diags_log.with_name("verify_config_diags.log")
    result = _ats.run_shell(f"PROXY_CONFIG_DIAGS_LOGFILE_FILENAME={check_log.name} exec traffic_server -C verify_config")

    output = result.output + (check_log.read_text(errors="replace") if check_log.exists() else "")
    # The plugin saw its inline file, so the check wrote one before the Fatal().
    match = re.search(r"\[fatal_plugin_init\] argument (\S*/\.fatal_plugin_init_inline_1\.check\.\S+\.conf) exists", output)
    assert match, output
    assert re.search(r"FATAL: \[fatal_plugin_init\] stopping in TSPluginInit", output), output
    assert result.returncode == 70, output
    assert not Path(match.group(1)).exists(), output
    assert list(_ats.config_directory.glob(".*.check.*")) == []
