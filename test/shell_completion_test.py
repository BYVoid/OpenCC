#!/usr/bin/env python3
#
# Open Chinese Convert
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#
"""Keep the opencc shell completion scripts in sync with the CLI.

The options are read from src/tools/CommandLineMain.cpp and the built-in
configuration names from data/config/*.json, so adding, renaming or removing
an option or a built-in config without updating the bash, zsh and fish
completion scripts under src/tools/completion/ makes this test fail.
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

SOURCE_DIR = os.path.abspath(
    os.environ.get(
        "OPENCC_SOURCE_DIR",
        sys.argv[1] if len(sys.argv) > 1 else
        os.path.join(os.path.dirname(os.path.abspath(__file__)), os.pardir),
    )
)
COMMAND_LINE_MAIN = os.path.join(SOURCE_DIR, "src", "tools",
                                 "CommandLineMain.cpp")
CONFIG_DIR = os.path.join(SOURCE_DIR, "data", "config")
COMPLETION_DIR = os.path.join(SOURCE_DIR, "src", "tools", "completion")
BASH_COMPLETION = os.path.join(COMPLETION_DIR, "opencc.bash")
ZSH_COMPLETION = os.path.join(COMPLETION_DIR, "_opencc")
FISH_COMPLETION = os.path.join(COMPLETION_DIR, "opencc.fish")

# Options TCLAP's CmdLine adds by itself (see
# deps/tclap-*/include/tclap/CmdLine.h). Its "--"/"--ignore_rest" switch is
# deliberately not offered by the completion scripts.
TCLAP_BUILTIN_OPTIONS = [
    ("h", "help", False),
    ("", "version", False),
]


def find_shell(name):
    """Returns the path of a POSIX shell, or None to skip running it.

    Shells are not run on Windows, where "bash" may resolve to a WSL launcher
    without a distribution and the scripts are not used anyway.
    """
    if sys.platform == "win32":
        return None
    return shutil.which(name)


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def cli_options():
    """Returns [(short, long, takes_value)] declared by the opencc CLI."""
    source = read(COMMAND_LINE_MAIN)
    options = []
    for match in re.finditer(
            r'TCLAP::(ValueArg|SwitchArg|MultiArg)\b[^(;]*\(\s*'
            r'"([^"]*)"\s*,\s*"([^"]+)"', source):
        kind, short, long_name = match.groups()
        options.append((short, long_name, kind != "SwitchArg"))
    # Options parsed by hand before TCLAP sees the arguments.
    for long_name in sorted(set(re.findall(r'arg == "--([A-Za-z0-9_-]+)"',
                                           source))):
        options.append(("", long_name, True))
    options.extend(TCLAP_BUILTIN_OPTIONS)
    return options


def builtin_configs():
    return sorted(
        name for name in os.listdir(CONFIG_DIR)
        if name.endswith(".json") and not name.endswith(".schema.json"))


def long_flags_in(text):
    return set(re.findall(r"(?<![\w-])--([A-Za-z][A-Za-z0-9_-]*)", text))


def short_flags_in(text):
    return set(re.findall(r"(?<![\w-])-([A-Za-z])(?![\w-])", text))


class ShellCompletionTest(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.options = cli_options()
        cls.long_flags = {long_name for _, long_name, _ in cls.options}
        cls.short_flags = {short for short, _, _ in cls.options if short}
        cls.configs = builtin_configs()

    def test_sources_parsed(self):
        # Guard against the parser silently matching nothing.
        for expected in ("config", "input", "output", "in-place", "path",
                         "resource-zip", "help", "version"):
            self.assertIn(expected, self.long_flags)
        for expected in ("c", "i", "o", "h"):
            self.assertIn(expected, self.short_flags)
        self.assertIn("s2t.json", self.configs)

    def test_cli_lists_all_builtin_config_stems(self):
        stems = re.search(r"kBuiltInConfigStems\[\] = \{(.*?)\};",
                          read(COMMAND_LINE_MAIN), re.DOTALL)
        self.assertIsNotNone(stems)
        self.assertEqual(self.configs, sorted(
            stem + ".json" for stem in re.findall(r'"(\w+)"', stems.group(1))))

    def check_completion(self, path, long_flags, short_flags):
        text = read(path)
        self.assertEqual(
            set(), self.long_flags - long_flags,
            "long options missing from %s" % os.path.basename(path))
        self.assertEqual(
            set(), long_flags - self.long_flags,
            "unknown long options in %s" % os.path.basename(path))
        self.assertEqual(
            set(), self.short_flags - short_flags,
            "short options missing from %s" % os.path.basename(path))
        for config in self.configs:
            self.assertRegex(text, r"(?<![\w.-])%s(?![\w.-])" %
                             re.escape(config))

    def test_bash_completion_lists_all_options(self):
        text = read(BASH_COMPLETION)
        self.check_completion(BASH_COMPLETION, long_flags_in(text),
                              short_flags_in(text))

    def test_zsh_completion_lists_all_options(self):
        text = read(ZSH_COMPLETION)
        self.check_completion(ZSH_COMPLETION, long_flags_in(text),
                              short_flags_in(text))

    def test_fish_completion_lists_all_options(self):
        # Only look at the "complete" commands, joining continuation lines.
        text = read(FISH_COMPLETION).replace("\\\n", " ")
        commands = "\n".join(line for line in text.splitlines()
                             if line.startswith("complete "))
        self.check_completion(
            FISH_COMPLETION,
            set(re.findall(r"\s-l\s+([A-Za-z][A-Za-z0-9_-]*)", commands)),
            set(re.findall(r"\s-s\s+([A-Za-z])\b", commands)))

    def test_value_options_take_values_in_bash(self):
        # Every option that takes a value must be handled as the previous
        # word in the bash script, so that its value is completed instead of
        # another option.
        text = read(BASH_COMPLETION)
        prev_cases = re.search(r'case "\$prev" in(.*?)\besac\b', text,
                               re.DOTALL)
        self.assertIsNotNone(prev_cases)
        handled = long_flags_in(prev_cases.group(1))
        for _, long_name, takes_value in self.options:
            if takes_value:
                self.assertIn(long_name, handled)
            else:
                self.assertNotIn(long_name, handled)

    def run_bash_completion(self, *words, files=()):
        bash = find_shell("bash")
        if bash is None:
            self.skipTest("bash is not available")
        script = (
            'source "$1"; shift\n'
            'COMP_WORDS=("$@"); COMP_CWORD=$(( $# - 1 ))\n'
            '_opencc opencc "${COMP_WORDS[COMP_CWORD]}" '
            '"${COMP_WORDS[COMP_CWORD-1]}"\n'
            'printf "%s\\n" "${COMPREPLY[@]}"\n')
        # Run in an empty directory so that only the built-in config names,
        # not files that happen to match, are offered.
        with tempfile.TemporaryDirectory() as cwd:
            for name in files:
                open(os.path.join(cwd, name), "w").close()
            result = subprocess.run(
                [bash, "--norc", "--noprofile", "-c", script, "bash",
                 BASH_COMPLETION, "opencc"] + list(words),
                cwd=cwd, check=True, stdout=subprocess.PIPE,
                universal_newlines=True)
        return [line for line in result.stdout.split("\n") if line]

    def test_bash_completes_options(self):
        self.assertEqual(["--config"], self.run_bash_completion("--con"))
        self.assertEqual(["--in-place"], self.run_bash_completion("--in-"))
        self.assertEqual(["--input"], self.run_bash_completion("--inp"))
        self.assertEqual(["-c"], self.run_bash_completion("-c"))

    def test_bash_completes_config_names(self):
        replies = self.run_bash_completion("-c", "s2t")
        self.assertIn("s2t.json", replies)
        self.assertIn("s2tw.json", replies)
        self.assertNotIn("t2s.json", replies)
        self.assertEqual(
            self.run_bash_completion("-c", "s2t"),
            self.run_bash_completion("--config", "s2t"))

    def test_bash_completes_resource_zip_value(self):
        files = ("resources.zip",)
        expected = ["resources.zip"]
        self.assertEqual(expected, self.run_bash_completion(
            "--resource-zip", "", files=files))
        # "--resource-zip=" and "--resource-zip=res", as split by bash.
        self.assertEqual(expected, self.run_bash_completion(
            "--resource-zip", "=", files=files))
        self.assertEqual(expected, self.run_bash_completion(
            "--resource-zip", "=", "res", files=files))

    def check_syntax(self, shell, path):
        executable = find_shell(shell)
        if executable is None:
            self.skipTest("%s is not available" % shell)
        subprocess.run([executable, "-n", path], check=True)

    def test_bash_syntax(self):
        self.check_syntax("bash", BASH_COMPLETION)

    def test_zsh_syntax(self):
        self.check_syntax("zsh", ZSH_COMPLETION)

    def test_fish_syntax(self):
        self.check_syntax("fish", FISH_COMPLETION)


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1], verbosity=2)
