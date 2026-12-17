"""Compile the firmware sync/ACK, MQTT reassembly and plan transactions with fault doubles."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
component = root/"components/probe"
json = Path(os.environ["IDF_PATH"])/"components/json/cJSON"
cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cl"
msvc = Path(cc).stem.lower() == "cl"


def source(file, start, stop=None):
    s = (component/file).read_text(encoding="utf8")
    pos = s.index(start)
    return s[pos:s.index(stop,pos) if stop else None]


with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    # Only adapt GNU omitted operands for cl, keeping calls with side effects single.
    code = (source("management.h", "#define CHECK_RPC", "extern probe_config_t")
            .replace('return cJSON_GetStringValue(ITEM(o, k)) ?: "";',
                     'const char *s=cJSON_GetStringValue(ITEM(o,k)); return s?s:"";')
            + source("plans.h", "#ifdef PROBE_MANAGEMENT_TEST")
            .replace("e ?: (r ?: ESP_ERR_INVALID_RESPONSE)", "e ? e : (r ? r : ESP_ERR_INVALID_RESPONSE)")
            + source("report.c", "#define MAX_TARGETS", "static target_rt_t target_rt")
            + source("report.c", "static target_cfg_t targets", "static target_rt_t work")
            + source("report.c", "static esp_err_t load_error", "static esp_err_t publish_target")
            + source("report.c", "esp_err_t report_validate_primary", "void report_prepare")
            + source("report.c", "static bool parse_ack_json", "static const char *content_type")
            + source("report.c", "typedef struct {\n    char data[12288]", "static esp_err_t run_one_target")
            + "\n#define OTA_HOST_TEST\n"
            + source("update.c", "#define OTA_HDR_NEED", "static esp_err_t abort_write")
            + source("update.c", "static esp_err_t validate_header", "static esp_err_t finish"))
    (work/"firmware.inc").write_text(code,encoding="utf8")
    flags = (["/nologo","/std:clatest","/Zi","/fsanitize=address","/D_CRT_SECURE_NO_WARNINGS","/Fe:review.exe"]
             if msvc else ["-std=gnu17","-g","-fsanitize=address,undefined","-o","review.exe"])
    subprocess.run([cc,*flags,*(f"-I{d}" for d in [work,json,root/"tests/host",component/"include"]),
                    root/"tests/pr4_host.c",json/"cJSON.c"],cwd=work,check=True)
    subprocess.run([work/"review.exe"],cwd=work,check=True)
    jobs_code = (source("management.h", "#define CHECK_RPC", "extern probe_config_t")
                 .replace('return cJSON_GetStringValue(ITEM(o, k)) ?: "";',
                          'const char *s=cJSON_GetStringValue(ITEM(o,k)); return s?s:"";')
                 + source("plans.h", "#ifdef PROBE_MANAGEMENT_TEST")
                 .replace("e ?: (r ?: ESP_ERR_INVALID_RESPONSE)", "e ? e : (r ? r : ESP_ERR_INVALID_RESPONSE)")
                 + source("jobs.c", "#define MAX_JOBS", "void jobs_info")
                 .replace("j->cooldown_s ?: (j->period_s ?: 60)", "j->cooldown_s ? j->cooldown_s : (j->period_s ? j->period_s : 60)")
                 .replace("j->period_s ?: 60", "j->period_s ? j->period_s : 60")
                 .replace("fallback ?: job_result", "fallback ? fallback : job_result"))
    (work/"jobs.inc").write_text(jobs_code, encoding="utf8")
    jflags = (["/nologo","/std:clatest","/Zi","/fsanitize=address","/D_CRT_SECURE_NO_WARNINGS","/Fe:jobs_review.exe"]
              if msvc else ["-std=gnu17","-g","-fsanitize=address,undefined","-o","jobs_review.exe"])
    subprocess.run([cc,*jflags,*(f"-I{d}" for d in [work,json,root/"tests/host",component/"include"]),
                    root/"tests/pr4_jobs_host.c",json/"cJSON.c"],cwd=work,check=True)
    subprocess.run([work/"jobs_review.exe"],cwd=work,check=True)
