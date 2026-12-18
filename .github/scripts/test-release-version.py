"""Exercise the packaging steps offline with PyYAML, GNU tar, zip and zstd.

Use a tiny source archive and stand-in binaries. No tags leave the temporary
repository and this test never calls the publishing step.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile

import yaml


ROOT = Path(__file__).resolve().parents[2]


def jobs(name):
    path = ROOT / ".github/workflows" / (name + ".yml")
    return yaml.safe_load(path.read_text())["jobs"]


def step(job, name):
    return next(s["run"] for s in job["steps"]
                if s.get("id") == name or s["name"] == name)


def run(directory, script, *, fails=False, **env):
    result = subprocess.run(
        ["bash", "-eo", "pipefail", "-c", script], cwd=directory,
        env=dict(os.environ, GITHUB_OUTPUT=str(directory / "output"), **env),
        text=True, stdout=subprocess.PIPE)
    assert (result.returncode != 0) == fails, script
    return result.stdout.strip()


def outputs(directory):
    return dict(line.split("=", 1) for line in
                (directory / "output").read_text().splitlines())


def check(repo):
    source = jobs("build")["source"]
    release = jobs("coppermine-release")
    assert release["build"]["with"] == {
        "ref": "${{ github.sha }}", "version": "${{ needs.tag.outputs.version }}"}
    run(repo, """
        git init -q
        mkdir scripts
        cp "$ROOT/scripts/coppermine-version.sh" scripts/
        git add scripts
        git -c user.email=test@localhost -c user.name=Test commit -qm initial
    """, ROOT=str(ROOT))
    sha = run(repo, "git rev-parse HEAD")
    resolve = step(source, "version")
    run(repo, resolve, VERSION="")
    assert outputs(repo)["pkg_version"] == "0.0.0-0-unofficial-" + run(
        repo, "git rev-parse --short HEAD")
    run(repo, "git tag v0.0.9 && git tag v0.0.8")
    run(repo, resolve, VERSION="../invalid", fails=True)
    for i, version in enumerate(["0.1.10", "0.1.11", "0.1.10"]):
        work = repo / str(i)
        (work / "scripts").mkdir(parents=True)
        run(work, resolve, VERSION=version)
        assert outputs(work)["pkg_version"] == version
        # Skip downloading Meson subprojects in this fixture.
        archive = work / "scripts/archive-source.sh"
        archive.write_text('#!/bin/bash\ngit -C .. archive -o "$PWD/$1" --prefix="$2" HEAD\n')
        archive.chmod(0o755)
        run(work, step(source, "package").replace(
            "${{ steps.version.outputs.pkg_version }}", version))
        run(work, 'mkdir src && tar -xf "$SOURCE" -C src --strip-components=2',
            SOURCE=f"coppermine-{version}.tar.zst")
        header = run(work, "src/scripts/coppermine-version.sh src")
        assert f'COPPERMINE_VERSION       "{version}"' in header and sha in header

        run(work, step(jobs("build-windows")["generate_pdb"], "package_id"),
            VERSION=version)
        (work / "dist").mkdir()
        for key in ("pkg_filename", "pdb_filename"):
            with zipfile.ZipFile(work / "dist" / outputs(work)[key], "w") as archive:
                archive.writestr("fixture", header)
        assemble = step(release["publish"], "Assemble release files")
        assemble = assemble.replace("${{ github.repository }}", "example/test")
        assemble = assemble.replace("${{ github.sha }}", sha)
        assemble = assemble.replace("${{ needs.build.outputs.pkg_version }}", version)
        env = dict(VERSION=version, TAG="v" + version)
        run(work, assemble, fails=True, **env)  # Missing firmware.
        run(work, 'make -C "$ROOT/firmware" BUILD="$PWD/fw" "$PWD/fw/version.stamp"',
            ROOT=str(ROOT), FW_VERSION=version)
        stamp = work / "fw/version.stamp"
        assert stamp.read_text().strip() == version
        stamp.rename(work / "dist" / f"coppermine-firmware-{version}.bin")
        (work / ".github").symlink_to(ROOT / ".github")
        run(work, assemble, **env)
        manifest = json.loads((work / "release/manifest.json").read_text())
        assert manifest["version"] == version and manifest["commit"] == sha
        assert all(version in item["name"] for item in manifest["assets"].values())
        print(version, "passed")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp))
