#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""m3u8_checker.py - check channel URLs in .m3u8 playlists, drop dead ones,
and commit + push the cleaned files to git.

Run manually from any directory, for example:

    python m3u8_checker.py --list
    python m3u8_checker.py fengjing.m3u8 --dry-run
    python m3u8_checker.py fengjing.m3u8
    python m3u8_checker.py dianshi.m3u8 guangbo.m3u8 --workers 32
    python m3u8_checker.py all --no-push

By default a real run does: check -> backup -> rewrite -> git commit -> git push.
Use --dry-run to check without changing anything, --no-git to skip git,
--no-push to commit locally only.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import ssl
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import datetime
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.request import Request, urlopen

BASE_DIR = Path(__file__).resolve().parent          # the m3u8 repo directory
PARENT_DIR = BASE_DIR.parent                        # backups / reports live here
URL_RE = re.compile(r"^https?://", re.IGNORECASE)
USER_AGENT = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 " \
             "(KHTML, like Gecko) Chrome/122.0 Safari/537.36"


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="检测 m3u8 频道链接有效性，剔除失效链接，提交并推送 git。",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="示例:\n"
               "  python m3u8_checker.py --list\n"
               "  python m3u8_checker.py fengjing.m3u8 --dry-run\n"
               "  python m3u8_checker.py fengjing.m3u8\n"
               "  python m3u8_checker.py all --no-push\n",
    )
    p.add_argument("files", nargs="*", help="m3u8 文件名（可多个，支持部分名称），'all' 表示全部")
    p.add_argument("--list", action="store_true", help="只列出目录中的 m3u8 文件及频道数，不做检测")
    p.add_argument("--dry-run", action="store_true", help="只检测和报告，不改文件、不动 git")
    p.add_argument("--no-git", action="store_true", help="更新文件但不 commit / push")
    p.add_argument("--no-push", action="store_true", help="commit 但不 push")
    p.add_argument("--sync-duplicates", action="store_true", help="内容相同的副本文件一起更新")
    p.add_argument("--timeout", type=float, default=6.0, help="单个链接超时秒数（默认 6）")
    p.add_argument("--workers", type=int, default=16, help="并发检测线程数（默认 16）")
    p.add_argument("--retries", type=int, default=1, help="超时/连接错误的重试次数（默认 1）")
    p.add_argument("--referer", default="", help="可选的 Referer 请求头")
    p.add_argument("--header", action="append", default=[], metavar="K: V",
                   help="附加请求头，可重复，例如 --header 'Referer: https://example.com'")
    p.add_argument("--verify-ssl", action="store_true", help="校验 HTTPS 证书（默认不校验）")
    p.add_argument("--max-remove-pct", type=float, default=98.0,
                   help="失效比例超过该值时拒绝写回，防止网络故障误删（默认 98）")
    p.add_argument("--force", action="store_true", help="忽略失效比例保护")
    p.add_argument("--no-report", action="store_true", help="不写失效明细报告")
    return p


def discover_files() -> list[Path]:
    return sorted((f for f in BASE_DIR.glob("*.m3u8") if f.is_file()),
                  key=lambda p: p.name.lower())


def digest(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def resolve_files(names: list[str], sync_duplicates: bool) -> list[Path]:
    available = discover_files()
    if not available:
        raise ValueError(f"目录中没有 .m3u8 文件: {BASE_DIR}")

    if not names or (len(names) == 1 and names[0].lower() == "all"):
        targets = list(available)
    else:
        targets = []
        for raw in names:
            raw_l = raw.lower()
            by_path = Path(raw)
            if by_path.is_absolute() or by_path.parent != Path("."):
                cand = by_path.resolve()
                if cand.parent != BASE_DIR or cand.suffix.lower() != ".m3u8":
                    raise ValueError(f"只接受 {BASE_DIR} 目录下的 m3u8 文件: {raw}")
                matches = [cand] if cand.exists() else []
            else:
                matches = [f for f in available
                           if f.name.lower() == raw_l
                           or (not raw_l.endswith(".m3u8") and raw_l in f.name.lower())]
            if not matches:
                raise ValueError(f"找不到匹配的文件: {raw}")
            if len(matches) > 1:
                raise ValueError(f"文件名不唯一: {raw} -> {', '.join(m.name for m in matches)}")
            targets.append(matches[0])

    if sync_duplicates:
        groups: dict[str, list[Path]] = {}
        for f in available:
            groups.setdefault(digest(f), []).append(f)
        for f in list(targets):
            for twin in groups.get(digest(f), []):
                if twin not in targets:
                    targets.append(twin)

    return sorted(set(targets), key=lambda p: p.name.lower())


def report_duplicates(targets: list[Path]) -> None:
    groups: dict[str, list[Path]] = {}
    for f in discover_files():
        groups.setdefault(digest(f), []).append(f)
    for f in targets:
        twins = [t.name for t in groups.get(digest(f), []) if t != f]
        if twins:
            print(f"  ! {f.name} 与 {', '.join(twins)} 内容相同，本次未一起更新"
                  f"（需要同步请加 --sync-duplicates）")


def read_raw(path: Path) -> str:
    """Read text without translating CRLF into LF."""
    with path.open("r", encoding="utf-8", newline="") as fh:
        return fh.read()


def parse_playlist(text: str) -> tuple[list[str], list[dict], list[str]]:
    """Return (header lines, channel entries, trailing lines)."""
    lines = text.splitlines(keepends=True)
    header: list[str] = []
    pos = 0
    while pos < len(lines) and lines[pos].strip().startswith("#EXTM3U"):
        header.append(lines[pos])
        pos += 1

    entries: list[dict] = []
    block: list[str] = []
    for line in lines[pos:]:
        block.append(line)
        if URL_RE.match(line.strip()):
            title = ""
            for prev in reversed(block[:-1]):
                s = prev.strip()
                if s.startswith("#EXTINF"):
                    title = s.split(",", 1)[-1].strip()
                    break
            entries.append({"lines": block, "url": line.strip(), "title": title})
            block = []
    return header, entries, block


def make_opener(args: argparse.Namespace) -> object:
    ctx = ssl.create_default_context()
    if not args.verify_ssl:
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE

    extra: dict[str, str] = {}
    for raw in args.header:
        if ":" not in raw:
            raise ValueError(f"请求头格式应为 'K: V': {raw}")
        k, v = raw.split(":", 1)
        extra[k.strip()] = v.strip()
    if args.referer:
        extra.setdefault("Referer", args.referer)

    def open_url(url: str, timeout: float):
        headers = {"User-Agent": USER_AGENT, "Range": "bytes=0-1023", "Accept": "*/*"}
        headers.update(extra)
        return urlopen(Request(url, headers=headers), timeout=timeout, context=ctx)

    return open_url


def check_url(url: str, args: argparse.Namespace, open_url) -> tuple[bool, str]:
    last = "unknown"
    for attempt in range(args.retries + 1):
        try:
            with open_url(url, args.timeout) as resp:
                status = getattr(resp, "status", 0) or resp.getcode()
                resp.read(64)  # make sure bytes really arrive, not just headers
                if 200 <= status < 300:
                    return True, str(status)
                last = f"HTTP {status}"
        except HTTPError as exc:
            last = f"HTTP {exc.code}"
            if exc.code < 500:          # 403/404/410 etc. will not fix themselves
                return False, last
        except (URLError, TimeoutError, OSError) as exc:
            last = type(exc).__name__
        except Exception as exc:        # noqa: BLE001 - report unexpected failures
            last = f"{type(exc).__name__}: {exc}"[:80]
            return False, last
    return False, last


def check_file(path: Path, args: argparse.Namespace, open_url) -> dict:
    original = read_raw(path)
    header, entries, tail = parse_playlist(original)
    if not entries:
        return {"path": path, "total": 0, "alive": 0, "removed": [],
                "new_text": original, "skipped": True}

    # Check each distinct URL once; duplicates reuse the result.
    distinct = {e["url"] for e in entries}
    results: dict[str, tuple[bool, str]] = {}
    with ThreadPoolExecutor(max_workers=max(1, args.workers)) as pool:
        futures = {pool.submit(check_url, u, args, open_url): u for u in distinct}
        for fut in as_completed(futures):
            u = futures[fut]
            try:
                results[u] = fut.result()
            except Exception as exc:  # noqa: BLE001
                results[u] = (False, f"{type(exc).__name__}: {exc}"[:80])

    kept, removed = [], []
    for entry in entries:
        ok, reason = results.get(entry["url"], (False, "no-result"))
        if ok:
            kept.extend(entry["lines"])
        else:
            removed.append((entry["title"], entry["url"], reason))

    new_text = "".join(header + kept + tail)
    pct = 100.0 * len(removed) / len(entries)
    suspect = pct > args.max_remove_pct and not args.force
    return {"path": path, "total": len(entries), "alive": len(entries) - len(removed),
            "removed": removed, "new_text": new_text, "pct": pct, "suspect": suspect}


def timestamp() -> str:
    return datetime.now().strftime("%Y%m%d_%H%M%S")


def save_report(results: list[dict], stamp: str) -> Path | None:
    folder = PARENT_DIR / "reports"
    folder.mkdir(parents=True, exist_ok=True)
    out = folder / f"m3u8_check_{stamp}.txt"
    with out.open("w", encoding="utf-8", newline="\r\n") as fh:
        for r in results:
            fh.write(f"[{r['path'].name}] 检测 {r['total']} / 可用 {r['alive']} / "
                     f"失效 {len(r['removed'])}\n")
            for title, url, reason in r["removed"]:
                fh.write(f"  - {title} | {reason} | {url}\n")
            fh.write("\n")
    return out


def save_backup(path: Path, stamp: str) -> Path:
    folder = PARENT_DIR / "backup" / stamp
    folder.mkdir(parents=True, exist_ok=True)
    dest = folder / path.name
    dest.write_bytes(path.read_bytes())
    return dest


def atomic_write(path: Path, text: str) -> None:
    tmp = path.with_name(path.name + ".tmp")
    with tmp.open("w", encoding="utf-8", newline="") as fh:
        fh.write(text)
    os.replace(tmp, path)


def git(*argv: str, check: bool = True) -> subprocess.CompletedProcess:
    proc = subprocess.run(["git", "-C", str(BASE_DIR), *argv],
                          capture_output=True, text=True,
                          encoding="utf-8", errors="replace")
    if check and proc.returncode != 0:
        raise RuntimeError(f"git {' '.join(argv)} 失败:\n{proc.stderr.strip() or proc.stdout.strip()}")
    return proc


def commit_and_push(changed: list[Path], removed_count: int, push: bool) -> int:
    if not git("rev-parse", "--is-inside-work-tree", check=False).stdout.strip() == "true":
        raise RuntimeError(f"{BASE_DIR} 不是 git 仓库")

    rel = [str(p.relative_to(BASE_DIR)).replace("\\", "/") for p in changed]
    git("add", "--", *rel)
    staged = git("diff", "--cached", "--name-only").stdout.strip()
    if not staged:
        print("git: 没有实际改动，跳过 commit。")
        return 0

    names = ", ".join(p.name for p in changed)
    message = f"chore(m3u8): remove {removed_count} dead streams in {names}"
    cp = git("commit", "-m", message)
    print("git commit 完成:")
    print("  " + (cp.stdout.strip().splitlines() or [message])[0])

    if push:
        branch = git("rev-parse", "--abbrev-ref", "HEAD").stdout.strip()
        pr = git("push", "origin", branch, check=False)
        if pr.returncode != 0:
            print("git push 失败，请在手动确认后重试:")
            print((pr.stderr.strip() or pr.stdout.strip()))
            return 2
        print(f"git push 完成: origin/{branch}")
    return 0


def main() -> int:
    args = build_parser().parse_args()
    try:
        targets = resolve_files(args.files, args.sync_duplicates)
    except ValueError as exc:
        print(f"错误: {exc}", file=sys.stderr)
        return 1

    if args.list:
        print(f"m3u8 目录: {BASE_DIR}")
        for f in targets:
            _, entries, _ = parse_playlist(read_raw(f))
            print(f"  {f.name:<32} {len(entries):>5} 个频道")
        return 0

    open_url = make_opener(args)
    stamp = timestamp()
    results = []
    print(f"开始检测 {len(targets)} 个文件（并发 {args.workers}，超时 {args.timeout}s）...")
    for path in targets:
        r = check_file(path, args, open_url)
        results.append(r)
        if r["suspect"]:
            print(f"  ! {path.name}: 失效比例 {r['pct']:.1f}% 超过 "
                  f"{args.max_remove_pct}%，疑似网络故障，已跳过写回"
                  f"（确认要更新请加 --force）")
        else:
            print(f"  {path.name}: {r['total']} -> {r['alive']} 个频道，"
                  f"剔除 {len(r['removed'])} 个失效源")

    if not args.no_report:
        report = save_report(results, stamp)
        print(f"失效明细报告: {report}")

    if args.dry_run:
        print("--dry-run: 未修改文件，未操作 git。")
        return 0

    changed = []
    for r in results:
        if r["suspect"] or r["total"] == 0:
            continue
        if r["new_text"] == read_raw(r["path"]):
            continue
        backup = save_backup(r["path"], stamp)
        atomic_write(r["path"], r["new_text"])
        print(f"已更新 {r['path'].name}（备份: {backup}）")
        changed.append(r["path"])

    if not changed:
        print("没有文件需要提交。")
        report_duplicates(targets)
        return 0

    if args.no_git:
        print("--no-git: 已更新文件，未操作 git。")
        report_duplicates(targets)
        return 0

    try:
        code = commit_and_push(changed, sum(len(r["removed"]) for r in results), not args.no_push)
    except RuntimeError as exc:
        print(f"错误: {exc}", file=sys.stderr)
        return 1
    report_duplicates(targets)
    return code


if __name__ == "__main__":
    sys.exit(main())
