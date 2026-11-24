#!/usr/bin/env node
// A stand-in for `purrc`, for the extension's process-supervision tests (test/run.js). The real
// purrc starts a C++ compiler as its child; what the extension must get right is what happens to
// BOTH processes — so the modes that matter here start a child of their own and hold it.
//
// Behaviour is chosen by environment variables (the extension passes none, a spawned process
// inherits the test's):
//   FAKE_PURRC_MODE     answer | slow | hang | leak | flood | fail   (default: answer)
//   FAKE_PURRC_JSON     file whose text `--types` prints          (answer, slow)
//   FAKE_PURRC_STDERR   text `--check` writes to stderr           (answer, slow)
//   FAKE_PURRC_SLOW_MS  how long `slow` waits before answering    (default 150)
//   FAKE_PURRC_LOG      file each run appends one JSON line to at start and at normal exit
"use strict";

const fs = require("fs");
const cp = require("child_process");

const mode = process.env.FAKE_PURRC_MODE || "answer";
const args = process.argv.slice(2);
const kind = args.includes("--types") ? "types" : args.includes("--check") ? "check" : "other";
const log = (entry) => {
  if (process.env.FAKE_PURRC_LOG) fs.appendFileSync(process.env.FAKE_PURRC_LOG, JSON.stringify(entry) + "\n");
};

let stdin = "";
process.stdin.on("data", (d) => { stdin += d; });
process.stdin.on("error", () => {});

function answer() {
  if (kind === "types") {
    process.stdout.write(process.env.FAKE_PURRC_JSON ? fs.readFileSync(process.env.FAKE_PURRC_JSON, "utf8") : "");
  } else if (process.env.FAKE_PURRC_STDERR) {
    process.stderr.write(process.env.FAKE_PURRC_STDERR);
  }
  log({ event: "end", pid: process.pid, kind });
  process.exitCode = kind === "check" && process.env.FAKE_PURRC_STDERR ? 1 : 0;
}

process.stdin.on("end", () => {
  // Everything the extension handed over, so a test can assert on the exact invocation.
  log({ event: "start", pid: process.pid, kind, args, stdin, cwd: process.cwd() });
  if (mode === "answer") {
    answer();
  } else if (mode === "slow") {
    setTimeout(answer, parseInt(process.env.FAKE_PURRC_SLOW_MS || "150", 10));
  } else if (mode === "fail") {
    process.exitCode = 1;
  } else if (mode === "hang") {
    // The stand-in for the C++ compiler: a child in the SAME process group that would run for a
    // minute. Killing only this process leaves it behind — exactly the hazard under test.
    const child = cp.spawn(process.execPath, ["-e", "setTimeout(() => {}, 60000)"], { stdio: "ignore" });
    log({ event: "hung", pid: process.pid, child: child.pid, kind });
    setInterval(() => {}, 1000);
  } else if (mode === "leak") {
    // Exit normally while a child that ignores SIGTERM lives on in this process group.
    const child = cp.spawn(process.execPath, ["-e", "process.on('SIGTERM', () => {}); setTimeout(() => {}, 60000)"],
                           { stdio: "ignore" });
    setTimeout(() => {   // give the child a moment to install its handler, then leave it behind
      log({ event: "leaked", pid: process.pid, child: child.pid, kind });
      process.exit(0);
    }, 150);
  } else if (mode === "flood") {
    const chunk = "x".repeat(1 << 16);
    const pump = () => { while (process.stdout.write(chunk)) { /* until the pipe pushes back */ } };
    process.stdout.on("drain", pump);
    pump();
  }
});
