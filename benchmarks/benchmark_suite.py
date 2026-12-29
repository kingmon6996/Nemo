#!/usr/bin/env python3
"""Run the Nemo benchmark programs and write an index of their reports."""

import argparse
import datetime
import subprocess
import sys
import tempfile
from pathlib import Path

BENCHMARK_DIR = Path(__file__).resolve().parent
PROJECT_ROOT = BENCHMARK_DIR.parent
DOCS_REPORT = PROJECT_ROOT / "docs" / "benchmarks.md"
RESULTS_MARKER = "## Recorded benchmark results"


def run(script, arguments):
    command = [sys.executable, str(BENCHMARK_DIR / script)] + arguments
    completed = subprocess.run(command, cwd=str(PROJECT_ROOT), check=False)
    return completed.returncode == 0


def report_body(path):
    lines = []
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith(("Generated:", "- Python:", "- Platform:", "- Nemo:", "- Connection:")):
            continue
        if line.startswith("# "):
            continue
        elif line.startswith("## "):
            line = "#### " + line[3:]
        elif line.startswith("### "):
            line = "##### " + line[4:]
        line = line.replace("](../docs/", "](./")
        lines.append(line)
    return lines


def write_consolidated_docs(report_dir, reports, run_status, args):
    existing_docs = DOCS_REPORT.read_text(encoding="utf-8")
    docs_base = existing_docs.split(RESULTS_MARKER, 1)[0].rstrip()
    lines = [
        docs_base,
        "",
        RESULTS_MARKER,
        "",
        "Recorded: {0}".format(datetime.datetime.now(datetime.timezone.utc).isoformat()),
        "",
        "This section contains the latest generated benchmark results. Host, OS, "
        "software-version, and connection-setting metadata are intentionally "
        "omitted; timing values remain run-specific, not guarantees.",
        "",
        "- Default-suite comparison rows: {0:,}; coverage rows: {1:,}; "
        "batch size: {2:,}; query repetitions: {3}.".format(
            args.rows, args.coverage_rows, args.batch_size, args.repeats
        ),
    ]
    for (title, report_name), succeeded in zip(reports, run_status):
        report_path = report_dir / report_name
        lines.extend(["", "### {0}".format(title), ""])
        if report_path.exists():
            lines.extend(report_body(report_path))
        else:
            lines.append(
                "Status: {0}; no report was produced.".format(
                    "PASS" if succeeded else "FAIL"
                )
            )
    lines.extend(["", "### Suite status", ""])
    for (title, _), succeeded in zip(reports, run_status):
        lines.append(
            "- {0}: {1}".format(title, "PASS" if succeeded else "FAIL")
        )
    DOCS_REPORT.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("Consolidated benchmark results written to {0}".format(DOCS_REPORT))


def write_report_index(report_dir, reports, run_status, args):
    index_path = report_dir / "benchmark_suite_report.md"
    lines = [
        "# Nemo benchmark suite",
        "",
        "Completed: {0}".format(datetime.datetime.now(datetime.timezone.utc).isoformat()),
        "",
        "- Comparison rows: {0:,}; coverage rows: {1:,}; batch size: {2:,}; lookups: {3:,}.".format(
            args.rows, args.coverage_rows, args.batch_size, args.lookups
        ),
        "",
        "## Reports",
        "",
    ]
    for (title, report_name), succeeded in zip(reports, run_status):
        state = "PASS" if succeeded else "FAIL (see report)"
        lines.append("- [{0}](./{1}) - {2}".format(title, report_name, state))
    lines.append("")
    index_path.write_text("\n".join(lines), encoding="utf-8")
    print("Benchmark suite report written to {0}".format(index_path))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--rows", type=int, default=10000)
    parser.add_argument("--batch-size", type=int, default=1000)
    parser.add_argument("--lookups", type=int, default=1000)
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--coverage-rows", type=int, default=1000)
    parser.add_argument(
        "--report-dir",
        type=Path,
        default=None,
    )
    args = parser.parse_args()
    if min(
        args.rows,
        args.batch_size,
        args.lookups,
        args.repeats,
        args.coverage_rows,
    ) < 1:
        parser.error("all sizes and repeat counts must be positive")
    if args.lookups > args.rows:
        parser.error("lookups cannot exceed rows")

    reports = [
        ("Nemo vs SQLite", "benchmark_report.md"),
        ("20,000-row comparison scenario", "benchmark_write_scenario_report.md"),
        ("Datatype and API coverage", "library_coverage_report.md"),
        ("SQL built-in functions", "sql_functions_report.md"),
        ("SQL features and connectors", "sql_features_report.md"),
        ("Speed guard", "speedguard_report.md"),
    ]

    temporary_report_dir = None
    if args.report_dir is None:
        temporary_report_dir = tempfile.TemporaryDirectory(
            prefix="nemo-benchmark-reports-"
        )
        report_dir = Path(temporary_report_dir.name)
    else:
        report_dir = args.report_dir.resolve()
        report_dir.mkdir(parents=True, exist_ok=True)

    run_status = []
    try:
        run_status.append(
            run(
                "benchmark_nemo_vs_sqlite.py",
                [
                    "--rows", str(args.rows),
                    "--batch-size", str(args.batch_size),
                    "--lookups", str(args.lookups),
                    "--repeats", str(args.repeats),
                    "--report", str(report_dir / reports[0][1]),
                ],
            )
        )
        run_status.append(
            run(
                "benchmark_nemo_vs_sqlite.py",
                [
                    "--rows", "20000",
                    "--batch-size", "500",
                    "--lookups", "100",
                    "--repeats", str(args.repeats),
                    "--report", str(report_dir / reports[1][1]),
                ],
            )
        )
        run_status.append(
            run(
                "benchmark_library_coverage.py",
                [
                    "--rows", str(args.coverage_rows),
                    "--batch-size", str(args.batch_size),
                    "--report", str(report_dir / reports[2][1]),
                ],
            )
        )
        run_status.append(
            run(
                "benchmark_sql_functions.py",
                [
                    "--repeats", str(args.repeats),
                    "--report", str(report_dir / reports[3][1]),
                ],
            )
        )
        run_status.append(
            run(
                "benchmark_sql_features.py",
                ["--report", str(report_dir / reports[4][1])],
            )
        )
        run_status.append(
            run(
                "benchmark_speedguard.py",
                [
                    "--rows", str(args.rows),
                    "--batch-size", str(args.batch_size),
                    "--lookups", str(args.lookups),
                    "--report", str(report_dir / reports[5][1]),
                ],
            )
        )

        if temporary_report_dir is None:
            write_report_index(report_dir, reports, run_status, args)
        else:
            write_consolidated_docs(report_dir, reports, run_status, args)
    finally:
        if temporary_report_dir is not None:
            temporary_report_dir.cleanup()

    if not all(run_status):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
