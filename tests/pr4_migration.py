"""Build two isolated firmware fixtures. Does not open a port or flash."""
import argparse
import hashlib
import io
import os
from pathlib import Path
import subprocess
import sys
import zipfile

repo = Path(__file__).resolve().parents[1]


def build(version, commit, folder, ns, digest=None):
    tree = folder / f"schema{version}"
    tree.mkdir(parents=True, exist_ok=False)
    archive = subprocess.check_output(["git", "archive", "--format=zip", commit, "components", "main",
                                      "CMakeLists.txt", "partitions.csv", "sdkconfig.defaults"],cwd=repo)
    with zipfile.ZipFile(io.BytesIO(archive)) as src:
        src.extractall(tree)

    def replace(file, old, new):
        path = tree / file
        text = path.read_text(encoding="utf8")
        assert old in text
        path.write_text(text.replace(old, new, 1),encoding="utf8")
    replace("components/probe/manager.c", '#define CONFIG_NS "probe"', f'#define CONFIG_NS "{ns}"')
    header = f'#define FIXTURE_NAMESPACE "{ns}"\n'
    if version == 7:
        header += '#define COMPANION_SHA256 {' + ','.join(map(str,digest)) + '}\n'
        replace("main/main.c", "esp_err_t err = probe_start();",
                "esp_err_t err = probe_start(); extern void fixture_run(void); if (!err) fixture_run();")
        with (tree/"sdkconfig.defaults").open("a") as f:
            f.write("\nCONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y\n")
    else:
        replace("sdkconfig.defaults", "CONFIG_ESP_CONSOLE_UART_DEFAULT=y", "CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y")
        replace("main/main.c", "int64_t left = next", "extern void fixture_tick(void); fixture_tick(); int64_t left = next")
        replace("main/main.c", "probe_dispatch((left + 999)/1000 + portTICK_PERIOD_MS);", "probe_dispatch(500);")
    (tree/"main/fixture.h").write_text(header)
    (tree/"main/fixture.c").write_bytes((repo/"tests/pr4_migration.c").read_bytes())
    replace("main/CMakeLists.txt", 'SRCS "main.c" REQUIRES probe', 'SRCS "main.c" "fixture.c" REQUIRES probe app_update nvs_flash')
    if version!=7:
        with (tree/"main/CMakeLists.txt").open("a") as f:
            f.write('\ntarget_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=management_start")\n')
    subprocess.run([sys.executable, Path(os.environ["IDF_PATH"])/"tools/idf.py", "build"], cwd=tree,check=True)
    image = (tree/"build/rf_probe.bin").read_bytes()
    print(commit, ns, version, len(image),hashlib.sha256(image).hexdigest(),flush=True)
    assert image[-32:]==hashlib.sha256(image[:-32]).digest()
    return image[-32:]


if __name__=="__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("folder",type=Path)
    parser.add_argument("--revision",default="HEAD")
    parser.add_argument("--namespace",required=True)
    args = parser.parse_args()
    if not args.namespace.startswith("mig7_") or not args.namespace[5:].isalnum() or len(args.namespace)>15:
        parser.error("use a fresh isolated mig7_ namespace")
    digest = build(9,args.revision,args.folder,args.namespace)
    build(7,"1670b85cf9dd7b18b327df211c2420205b940e4a",args.folder,args.namespace,digest)
