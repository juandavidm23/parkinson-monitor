# exportar_piloto.py — exporta a CSV las ventanas analizadas que el procesador guarda en InfluxDB
# (measurement "features"). Ejecutar en la Raspberry Pi, en la misma carpeta que config.py:
#
#   python3 exportar_piloto.py                                   # todos los registros
#   python3 exportar_piloto.py --desde 2026-09-01 --hasta 2026-10-10
#
# Fechas en hora de Colombia (UTC-5); --hasta incluye ese día completo.
import argparse
import csv
from collections import OrderedDict
from datetime import date, datetime, timedelta, timezone

from influxdb import InfluxDBClient

try:
    from config import INFLUX_HOST, INFLUX_PORT, INFLUX_DB
except ImportError:
    INFLUX_HOST, INFLUX_PORT, INFLUX_DB = "localhost", 8086, None

COL = timezone(timedelta(hours=-5))
ETIQUETAS = ["device_id", "patient_id", "session_id"]
CAMPOS = ["tremor", "freq_acc", "ecg_rms", "acc_mag"]


def limite_utc(dia: str, sumar_dia=False) -> str:
    d = date.fromisoformat(dia) + timedelta(days=1 if sumar_dia else 0)
    inicio_col = datetime(d.year, d.month, d.day, tzinfo=COL)
    return inicio_col.astimezone(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def main():
    ap = argparse.ArgumentParser(description="Exporta las ventanas del piloto a CSV")
    ap.add_argument("--db", default=INFLUX_DB, help="nombre de la base (por defecto, el de config.py)")
    ap.add_argument("--desde", help="AAAA-MM-DD, hora de Colombia")
    ap.add_argument("--hasta", help="AAAA-MM-DD, hora de Colombia, inclusive")
    ap.add_argument("--salida", default="piloto_features.csv")
    a = ap.parse_args()
    if not a.db:
        raise SystemExit("No encontré config.py: indica la base con --db NOMBRE")

    cond = []
    if a.desde:
        cond.append(f"time >= '{limite_utc(a.desde)}'")
    if a.hasta:
        cond.append(f"time < '{limite_utc(a.hasta, sumar_dia=True)}'")
    q = 'SELECT * FROM "features"' + (" WHERE " + " AND ".join(cond) if cond else "")

    cli = InfluxDBClient(host=INFLUX_HOST, port=INFLUX_PORT, database=a.db)
    filas = list(cli.query(q, epoch="ms").get_points())
    if not filas:
        raise SystemExit("La consulta no devolvió registros. Revisa la base y las fechas.")
    filas.sort(key=lambda r: r["time"])

    sesiones = OrderedDict()
    with open(a.salida, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["hora_colombia", "epoch_ms"] + ETIQUETAS + CAMPOS)
        for r in filas:
            t = datetime.fromtimestamp(r["time"] / 1000, tz=COL)
            w.writerow([t.isoformat(timespec="milliseconds"), r["time"]]
                       + [r.get(k, "") for k in ETIQUETAS] + [r.get(k, "") for k in CAMPOS])
            s = sesiones.setdefault((r.get("patient_id"), r.get("session_id")), [t, t, 0])
            s[1] = t
            s[2] += 1

    print(f"{len(filas)} ventanas exportadas a {a.salida}\n")
    print(f"{'paciente':12} {'sesion':26} {'inicio':19} {'fin':8} {'min':>6} {'ventanas':>8}")
    for (pac, ses), (ini, fin, n) in sesiones.items():
        mins = (fin - ini).total_seconds() / 60
        print(f"{str(pac):12} {str(ses):26} {ini:%Y-%m-%d %H:%M:%S} {fin:%H:%M:%S} {mins:6.1f} {n:8d}")


if __name__ == "__main__":
    main()
