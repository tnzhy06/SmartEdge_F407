"""CSV 实时录制与 M5 TF 卡日志（/logs/YYYYMMDD.csv）离线回放解析服务。

严格兼容 SRS 4.6 节定义的 11 列 CSV 表头：
timestamp,temp_c,humi_rh,sensor_valid,mode,fan_state,target_rpm,actual_rpm,fault_mask,event,reset_reason
"""

from __future__ import annotations

import csv
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
from typing import TextIO

from smartedge_host.protocol.models import CtrlMode, DeviceSnapshot, FaultFlag

CSV_HEADER = [
    "timestamp",
    "temp_c",
    "humi_rh",
    "sensor_valid",
    "mode",
    "fan_state",
    "target_rpm",
    "actual_rpm",
    "fault_mask",
    "event",
    "reset_reason",
]


@dataclass
class CsvReplayData:
    """从本地或 M5 TF 卡 CSV 文件加载的回放数据集。"""

    source_path: Path
    times_sec: list[float] = field(default_factory=list)
    timestamps: list[str] = field(default_factory=list)
    temps_c: list[float] = field(default_factory=list)
    humis_rh: list[float] = field(default_factory=list)
    target_rpms: list[int] = field(default_factory=list)
    actual_rpms: list[int] = field(default_factory=list)
    fault_masks: list[int] = field(default_factory=list)
    events: list[tuple[float, str, str]] = field(default_factory=list)  # (sec, event, timestamp)


class CsvRecorder:
    """将实时轮询快照流式写入与固件格式一致的 CSV 文件。"""

    def __init__(self, path: str | Path) -> None:
        self.path = Path(path)
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self._fp: TextIO | None = self.path.open("w", encoding="utf-8", newline="")
        self._writer = csv.writer(self._fp)
        self._writer.writerow(CSV_HEADER)
        self._fp.flush()
        self.row_count = 0
        self._prev_fault: FaultFlag | None = None
        self._prev_mode: CtrlMode | None = None

    @property
    def is_open(self) -> bool:
        return self._fp is not None and not self._fp.closed

    def write_snapshot(self, snap: DeviceSnapshot, forced_event: str | None = None) -> None:
        if not self.is_open or self._fp is None:
            return

        if forced_event:
            event = forced_event
        elif self._prev_fault is not None and snap.fault_mask != self._prev_fault:
            event = "FAULT_SET" if int(snap.fault_mask) > int(self._prev_fault) else "FAULT_CLEAR"
        elif self._prev_mode is not None and snap.ctrl_mode != self._prev_mode:
            event = f"MODE_{snap.ctrl_mode.csv_code}"
        else:
            event = "PERIODIC"

        self._prev_fault = snap.fault_mask
        self._prev_mode = snap.ctrl_mode

        ts_str = (
            snap.device_rtc_str
            if snap.rtc_local_unix > 0
            else snap.captured_at.strftime("%Y-%m-%d %H:%M:%S")
        )
        self._writer.writerow(
            [
                ts_str,
                f"{snap.temp_c:.1f}",
                f"{snap.humi_rh:.1f}",
                1 if snap.sensor_valid else 0,
                snap.ctrl_mode.csv_code,
                snap.fan_state.csv_code,
                snap.target_rpm,
                snap.actual_rpm,
                f"0x{int(snap.fault_mask):04X}",
                event,
                snap.reset_reason.short_code,
            ]
        )
        self._fp.flush()
        self.row_count += 1

    def close(self) -> None:
        if self._fp is not None and not self._fp.closed:
            self._fp.flush()
            self._fp.close()
        self._fp = None


def _parse_timestamp(ts_text: str) -> datetime | None:
    text = ts_text.strip()
    for fmt in ("%Y-%m-%d %H:%M:%S", "%Y/%m/%d %H:%M:%S", "%Y-%m-%dT%H:%M:%S"):
        try:
            return datetime.strptime(text, fmt)
        except ValueError:
            continue
    return None


def _parse_int_auto(text: str, default: int = 0) -> int:
    s = text.strip()
    if not s:
        return default
    try:
        return int(s, 0)
    except ValueError:
        return default


def load_csv_log(path: str | Path) -> CsvReplayData:
    """加载上位机录制或 M5 TF 卡导出的 CSV 日志文件用于曲线回放。"""
    file_path = Path(path)
    data = CsvReplayData(source_path=file_path)

    with file_path.open("r", encoding="utf-8-sig", newline="") as fp:
        reader = csv.DictReader(fp)
        if not reader.fieldnames:
            raise ValueError("CSV 文件为空或缺少表头")

        t0: datetime | None = None
        fallback_idx = 0
        for row in reader:
            if not row:
                continue
            ts_str = (row.get("timestamp") or "").strip()
            dt = _parse_timestamp(ts_str)
            if dt is not None:
                if t0 is None:
                    t0 = dt
                rel_sec = max(0.0, (dt - t0).total_seconds())
            else:
                rel_sec = float(fallback_idx)
            fallback_idx += 1

            try:
                temp_c = float((row.get("temp_c") or "0").strip())
                humi_rh = float((row.get("humi_rh") or "0").strip())
            except ValueError:
                continue

            target_rpm = _parse_int_auto(row.get("target_rpm") or "0")
            actual_rpm = _parse_int_auto(row.get("actual_rpm") or "0")
            fault_mask = _parse_int_auto(row.get("fault_mask") or "0")
            event = (row.get("event") or "").strip()

            data.times_sec.append(rel_sec)
            data.timestamps.append(ts_str)
            data.temps_c.append(temp_c)
            data.humis_rh.append(humi_rh)
            data.target_rpms.append(target_rpm)
            data.actual_rpms.append(actual_rpm)
            data.fault_masks.append(fault_mask)

            if event and event.upper() not in ("PERIODIC", "NONE"):
                data.events.append((rel_sec, event, ts_str))

    if not data.times_sec:
        raise ValueError("CSV 文件中未解析到有效数据行")
    return data
