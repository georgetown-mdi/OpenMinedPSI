// Bench only (spike/data-path-time, never merged): where the PSI engine's time
// an element goes. Drives the bench entry points of the bench WebAssembly
// module (psi_wasm_node_bench.js) or the native addon (psi_native.node, which
// carries them). <backend> is wasm or native. Suites as in curve-bench.mjs:
// 0 P-256 try-and-increment, 1 P-256 SSWU_RO, 2 P-384 SSWU_RO. Every command
// prints JSON lines on stdout; run node with --expose-gc so each timed call
// starts after a collection.
//
//   node data-path-bench.mjs primitives <backend> <module> <calls> <rounds>
//       <batch> <sha> [curves]
//     The curve primitives on one thread, per curve (P-256,P-384): hashing to
//     the curve, decoding, scalar multiplication, encoding, and the affine
//     conversion per point and batched over <batch> points. One record per
//     curve with every round, and one summary per operation: median and
//     minimum microseconds a call.
//
//   node data-path-bench.mjs profile <backend> <module> <N> <reps> <sha>
//       [suites] [paired]
//     The four operations on one thread with the stage timers on, over the
//     inputs curve-bench.mjs times (server element-0.., client from N/2), one
//     warmup at N/10, suites rotated per repetition. Per operation: the JS
//     total, each stage, and the share of the total the stages leave
//     unattributed, which must be at most 5%. With [paired] 1 (the default)
//     each operation also runs with the timers off on fresh keys, for the
//     timers' overhead. Threaded totals come from curve-bench.mjs time.
//
//   node data-path-bench.mjs verify <wasm module> <native addon> <N> [suites]
//     Per suite, on one key pair: the setup, request, response and
//     intersection from the WebAssembly module and from the native addon,
//     each with the timers off, on and (native) threaded, must match byte for
//     byte, with an intersection of N/2.
//
//   node data-path-bench.mjs summarize <file.jsonl>...
//     Medians per backend, suite, operation and stage of the profile records,
//     and the worst unattributed share.

import fs from 'node:fs'
import os from 'node:os'
import path from 'node:path'
import { createRequire } from 'node:module'
import { performance } from 'node:perf_hooks'

const require = createRequire(import.meta.url)
const OPERATIONS = [
  'createSetupMessage',
  'createRequest',
  'processRequest',
  'getIntersection'
]
const ALL_SUITES = [0, 1, 2]
const TOLERANCE = 0.05

const value = ({ Value, Status }) => {
  if (Status) throw new Error(Status.Message)
  return Value
}
const emit = record => console.log(JSON.stringify(record))
const listOf = (text, all, parse = Number) =>
  text ? text.split(',').map(parse) : all
const median = xs => {
  const s = [...xs].sort((a, b) => a - b)
  const m = s.length >> 1
  return s.length % 2 ? s[m] : (s[m - 1] + s[m]) / 2
}

async function load(backend, modulePath) {
  let lib
  if (backend === 'native') {
    const addon = { exports: {} }
    process.dlopen(addon, path.resolve(modulePath))
    lib = addon.exports
  } else if (backend === 'wasm') {
    lib = await require(path.resolve(modulePath))()
  } else throw new Error(`unknown backend ${backend}`)
  if (typeof lib.benchProfileRead !== 'function')
    throw new Error(`${modulePath} carries no bench entry points`)
  return lib
}

const inputsFor = n => ({
  server: Array.from({ length: n }, (_, i) => `element-${i}`),
  client: Array.from({ length: n }, (_, i) => `element-${i + n / 2}`)
})

function clockReadNs(lib) {
  return JSON.parse(lib.benchPrimitives('P-256', 0, 0, 0)).clockReadNs
}

// One round of the four operations. `parties` gives the server and client;
// with `profiled` each call runs with the timers on and returns its stages.
function round(lib, parties, serverInputs, clientInputs, profiled) {
  const { server, client } = parties
  const out = {}
  const call = (name, fn) => {
    globalThis.gc?.()
    lib.benchProfileEnable(profiled)
    const t0 = performance.now()
    const result = value(fn())
    const jsMs = performance.now() - t0
    const profile = profiled ? JSON.parse(lib.benchProfileRead()) : null
    lib.benchProfileEnable(false)
    out[name] = { jsMs, profile }
    return result
  }
  const setup = call('createSetupMessage', () =>
    server.CreateSetupMessage(0, -1, serverInputs, lib.DataStructure.Raw)
  )
  const request = call('createRequest', () =>
    client.CreateRequest(clientInputs)
  )
  const response = call('processRequest', () => server.ProcessRequest(request))
  const intersection = call('getIntersection', () =>
    client.GetIntersection(setup, response)
  )
  return {
    ops: out,
    setup,
    request,
    response,
    intersection: Array.from(intersection)
  }
}

function freshParties(lib, suite) {
  return {
    server: value(lib.PsiServer.CreateWithNewKeyAndSuite(true, suite)),
    client: value(lib.PsiClient.CreateWithNewKeyAndSuite(true, suite))
  }
}

function keyedParties(lib, suite, keys) {
  return {
    server: value(
      lib.PsiServer.CreateFromKeyAndSuite(keys.server, true, suite)
    ),
    client: value(lib.PsiClient.CreateFromKeyAndSuite(keys.client, true, suite))
  }
}

function release(parties) {
  parties.server.delete()
  parties.client.delete()
}

async function primitives([
  backend,
  modulePath,
  callsText,
  roundsText,
  batchText,
  sha,
  curvesText
]) {
  const lib = await load(backend, modulePath)
  lib.benchSetMaxThreads(1)
  const calls = Number(callsText)
  const rounds = Number(roundsText)
  const batch = Number(batchText)
  for (const curve of listOf(curvesText, ['P-256', 'P-384'], String)) {
    const loadBefore = os.loadavg()
    const report = JSON.parse(lib.benchPrimitives(curve, calls, rounds, batch))
    if (report.error) throw new Error(`${curve}: ${report.error}`)
    emit({
      kind: 'primitives',
      backend,
      node: process.version,
      sha,
      loadBefore,
      loadAfter: os.loadavg(),
      ...report
    })
    for (const [operation, { calls: n, usPerCall }] of Object.entries(
      report.ops
    ))
      emit({
        kind: 'primitive',
        backend,
        curve,
        operation,
        calls: n,
        rounds: usPerCall.length,
        usMedian: median(usPerCall),
        usMin: Math.min(...usPerCall)
      })
    for (const [operation, reason] of Object.entries(report.skipped))
      emit({ kind: 'primitive-skipped', backend, curve, operation, reason })
  }
}

function profileRecord(base, operation, { jsMs, profile }, N, readNs) {
  const stagesNs = profile.stages
  const sumNs = Object.values(stagesNs).reduce((a, b) => a + b, 0)
  const totalNs = jsMs * 1e6
  const usPerElement = {}
  for (const [stage, ns] of Object.entries(stagesNs))
    usPerElement[stage] = ns / 1000 / N
  const unattributedShare = (totalNs - sumNs) / totalNs
  return {
    kind: 'profile',
    ...base,
    operation,
    N,
    jsMs,
    spanMs: profile.spanNs / 1e6,
    stagesSumMs: sumNs / 1e6,
    totalUsPerElement: (jsMs * 1000) / N,
    usPerElement,
    sumOverTotal: sumNs / totalNs,
    unattributedShare,
    withinTolerance: Math.abs(unattributedShare) <= TOLERANCE,
    marks: profile.marks,
    timerReadsMsEstimate: (profile.marks * readNs) / 1e6
  }
}

async function profile([
  backend,
  modulePath,
  nText,
  repsText,
  sha,
  suitesText,
  pairedText
]) {
  const lib = await load(backend, modulePath)
  lib.benchSetMaxThreads(1)
  const N = Number(nText)
  const reps = Number(repsText)
  const suites = listOf(suitesText, ALL_SUITES)
  const paired = (pairedText ?? '1') !== '0'
  const readNs = clockReadNs(lib)
  const warm = inputsFor(Math.round(N / 10))
  for (const suite of suites) {
    const parties = freshParties(lib, suite)
    round(lib, parties, warm.server, warm.client, true)
    release(parties)
  }
  const { server, client } = inputsFor(N)
  let failures = 0
  for (let rep = 0; rep < reps; rep += 1) {
    const loadBefore = os.loadavg()
    const started = new Date().toISOString()
    const order = suites.map((_, k) => suites[(k + rep) % suites.length])
    for (const suite of order) {
      const base = { backend, rep, suite, threads: 1 }
      const passes = paired ? [false, true] : [true]
      for (const profiled of passes) {
        const parties = freshParties(lib, suite)
        try {
          const result = round(lib, parties, server, client, profiled)
          if (result.intersection.length !== N / 2)
            throw new Error(
              `suite ${suite}: intersection ${result.intersection.length}`
            )
          for (const operation of OPERATIONS) {
            const op = result.ops[operation]
            if (!profiled) {
              emit({
                kind: 'profile-off',
                ...base,
                operation,
                N,
                jsMs: op.jsMs,
                totalUsPerElement: (op.jsMs * 1000) / N
              })
              continue
            }
            const record = profileRecord(base, operation, op, N, readNs)
            if (!record.withinTolerance) failures += 1
            emit(record)
          }
        } finally {
          release(parties)
        }
      }
    }
    emit({
      kind: 'rep',
      backend,
      rep,
      order,
      started,
      node: process.version,
      sha,
      clockReadNs: readNs,
      loadBefore,
      loadAfter: os.loadavg()
    })
  }
  if (failures > 0) {
    console.error(`${failures} operation(s) outside the 5% tolerance`)
    process.exitCode = 1
  }
}

const sameBytes = (a, b) =>
  a.length === b.length && a.every((byte, i) => byte === b[i])

async function verify([wasmPath, nativePath, nText, suitesText]) {
  const wasm = await load('wasm', wasmPath)
  const native = await load('native', nativePath)
  const N = Number(nText)
  const { server, client } = inputsFor(N)
  for (const suite of listOf(suitesText, ALL_SUITES)) {
    const first = freshParties(wasm, suite)
    const keys = {
      server: Uint8Array.from(first.server.GetPrivateKeyBytes()),
      client: Uint8Array.from(first.client.GetPrivateKeyBytes())
    }
    release(first)
    const runs = []
    for (const [name, lib, profiled, threads] of [
      ['wasm', wasm, false, 1],
      ['wasm-profiled', wasm, true, 1],
      ['native-threaded', native, false, 0],
      ['native-one-thread', native, false, 1],
      ['native-profiled', native, true, 1]
    ]) {
      lib.benchSetMaxThreads(threads)
      const parties = keyedParties(lib, suite, keys)
      try {
        runs.push({ name, ...round(lib, parties, server, client, profiled) })
      } finally {
        release(parties)
      }
    }
    const [reference] = runs
    const mismatches = []
    for (const run of runs.slice(1))
      for (const field of ['setup', 'request', 'response', 'intersection'])
        if (!sameBytes(Array.from(run[field]), Array.from(reference[field])))
          mismatches.push(`${run.name}.${field}`)
    const sizes = runs.map(r => r.intersection.length)
    const ok = mismatches.length === 0 && sizes.every(s => s === N / 2)
    emit({
      kind: 'verify',
      suite,
      N,
      runs: runs.map(r => r.name),
      setupBytes: reference.setup.length,
      requestBytes: reference.request.length,
      responseBytes: reference.response.length,
      intersectionSizes: sizes,
      mismatches,
      ok
    })
    if (!ok) process.exitCode = 1
  }
}

function summarize(files) {
  const records = files.flatMap(file =>
    fs
      .readFileSync(file, 'utf8')
      .split('\n')
      .filter(line => line.startsWith('{'))
      .map(line => JSON.parse(line))
  )
  const groups = new Map()
  const offGroups = new Map()
  for (const r of records) {
    const key = `${r.backend}|${r.suite}|${r.operation}|${r.N}`
    const target =
      r.kind === 'profile'
        ? groups
        : r.kind === 'profile-off'
          ? offGroups
          : null
    if (!target) continue
    if (!target.has(key)) target.set(key, [])
    target.get(key).push(r)
  }
  for (const [key, rows] of groups) {
    const [backend, suite, operation, N] = key.split('|')
    const stages = [...new Set(rows.flatMap(r => Object.keys(r.usPerElement)))]
    const usPerElement = {}
    for (const stage of stages)
      usPerElement[stage] = median(rows.map(r => r.usPerElement[stage] ?? 0))
    const off = offGroups.get(key)
    emit({
      kind: 'profile-summary',
      backend,
      suite: Number(suite),
      operation,
      N: Number(N),
      reps: rows.length,
      totalUsMedian: median(rows.map(r => r.totalUsPerElement)),
      totalUsOffMedian: off ? median(off.map(r => r.totalUsPerElement)) : null,
      usPerElement,
      sumOverTotalMedian: median(rows.map(r => r.sumOverTotal)),
      worstUnattributedShare: Math.max(
        ...rows.map(r => Math.abs(r.unattributedShare))
      ),
      allWithinTolerance: rows.every(r => r.withinTolerance)
    })
  }
}

const [command, ...args] = process.argv.slice(2)
const commands = { primitives, profile, verify, summarize }
if (!commands[command]) {
  console.error(
    'usage: data-path-bench.mjs primitives|profile|verify|summarize'
  )
  process.exit(2)
}
await commands[command](args)
