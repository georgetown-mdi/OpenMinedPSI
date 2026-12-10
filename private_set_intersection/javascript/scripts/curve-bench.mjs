// Times and sizes the PSI operations per cipher suite, on the WebAssembly
// module or the native addon, through the *AndSuite factories. Suites: 0 P-256
// with the SHA-256 map (the default), 1 P-256 with SSWU_RO, 2 P-384 with
// SSWU_RO. <backend> is wasm (a raw psi_wasm_node.js) or native (a
// psi_native.node). Every command prints JSON lines on stdout.
//
//   node curve-bench.mjs time <backend> <module> <N> <reps> <sha> [suites]
//     One warmup round at N/10, then <reps> repetitions, each running every
//     suite once in an order rotated by the repetition: fresh keys, then
//     CreateSetupMessage (Raw) over N server inputs, CreateRequest over N
//     client inputs half of which intersect, ProcessRequest, GetIntersection.
//     One line per operation, and one per repetition with the load average,
//     Node version and <sha>.
//
//   node curve-bench.mjs bytes <backend> <module> [N] [suites]
//     Per suite: the element lengths and first bytes in a setup, request and
//     response, the serialized Raw setup's bytes per element, the key bytes.
//
//   node curve-bench.mjs generate <backend> <module> <dir> <suite> <N>
//     Writes a round over N inputs v-0.. (both parties the same set) for the
//     memory command: server.key, client.key, setup.bin, request.bin,
//     response.bin.
//
//   node curve-bench.mjs memory <backend> <module> <dir> <suite> <op> <N>
//     One operation (createSetupMessage, createRequest, processRequest or
//     getIntersection) in this process, over <dir>'s round. On wasm: linear
//     memory before and after the call and before its last growth. On native:
//     RSS before the call and peak RSS. Run one per fresh process.
//
//   node curve-bench.mjs summarize <file.jsonl>...
//     Median and minimum microseconds an element per backend, suite and
//     operation, and the ratio to suite 0 within each repetition.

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

const value = ({ Value, Status }) => {
  if (Status) throw new Error(Status.Message)
  return Value
}
const emit = record => console.log(JSON.stringify(record))
const suiteList = text => (text ? text.split(',').map(Number) : ALL_SUITES)

let wasmMemory
let beforeLastGrowth = 0
const wasmBytes = () => wasmMemory?.buffer.byteLength ?? 0

async function load(backend, modulePath) {
  if (backend === 'native') {
    const addon = { exports: {} }
    process.dlopen(addon, path.resolve(modulePath))
    return addon.exports
  }
  if (backend !== 'wasm') throw new Error(`unknown backend ${backend}`)
  // The engine's linear memory is an export of the instance the module
  // creates; capture it as the instance is made, and note its length before
  // each growth.
  const capture = result => {
    const instance = result.instance ?? result
    for (const exported of Object.values(instance.exports ?? {}))
      if (exported instanceof WebAssembly.Memory) wasmMemory ??= exported
    return result
  }
  const instantiate = WebAssembly.instantiate
  WebAssembly.instantiate = (...args) => instantiate(...args).then(capture)
  const grow = WebAssembly.Memory.prototype.grow
  WebAssembly.Memory.prototype.grow = function (delta) {
    beforeLastGrowth = this.buffer.byteLength
    return grow.call(this, delta)
  }
  const lib = await require(path.resolve(modulePath))()
  WebAssembly.instantiate = instantiate
  if (!wasmMemory) throw new Error('no WebAssembly.Memory export found')
  return lib
}

// The length-delimited fields numbered `field` at the top level of a
// protobuf message.
function protoFields(bytes, field) {
  const out = []
  let i = 0
  const varint = () => {
    let result = 0
    let shift = 1
    for (;;) {
      const byte = bytes[i++]
      result += (byte & 0x7f) * shift
      if (byte < 0x80) return result
      shift *= 128
    }
  }
  while (i < bytes.length) {
    const key = varint()
    const wire = key & 7
    if (wire === 0) varint()
    else if (wire === 2) {
      const length = varint()
      if (key >>> 3 === field) out.push(bytes.subarray(i, i + length))
      i += length
    } else throw new Error(`unexpected wire type ${wire}`)
  }
  return out
}

const setupElements = setup => protoFields(protoFields(setup, 1)[0], 1)
const requestElements = request => protoFields(request, 2)
const responseElements = response => protoFields(response, 1)

function describe(elements) {
  return {
    count: elements.length,
    lengths: [...new Set(elements.map(e => e.length))],
    firstBytes: [...new Set(elements.map(e => e[0]))].sort((a, b) => a - b)
  }
}

function round(lib, suite, serverInputs, clientInputs) {
  const server = value(lib.PsiServer.CreateWithNewKeyAndSuite(true, suite))
  const client = value(lib.PsiClient.CreateWithNewKeyAndSuite(true, suite))
  const ms = {}
  const timed = (name, call) => {
    globalThis.gc?.()
    const t0 = performance.now()
    const result = value(call())
    ms[name] = performance.now() - t0
    return result
  }
  try {
    const setup = timed('createSetupMessage', () =>
      server.CreateSetupMessage(0, -1, serverInputs, lib.DataStructure.Raw)
    )
    const request = timed('createRequest', () =>
      client.CreateRequest(clientInputs)
    )
    const response = timed('processRequest', () =>
      server.ProcessRequest(request)
    )
    const intersection = timed('getIntersection', () =>
      client.GetIntersection(setup, response)
    )
    return { ms, intersectionSize: intersection.length }
  } finally {
    server.delete()
    client.delete()
  }
}

async function time([backend, modulePath, nText, repsText, sha, suitesText]) {
  const lib = await load(backend, modulePath)
  const N = Number(nText)
  const reps = Number(repsText)
  const suites = suiteList(suitesText)
  const inputs = n => ({
    server: Array.from({ length: n }, (_, i) => `element-${i}`),
    client: Array.from({ length: n }, (_, i) => `element-${i + n / 2}`)
  })
  const warm = inputs(Math.round(N / 10))
  for (const suite of suites) round(lib, suite, warm.server, warm.client)
  const { server, client } = inputs(N)
  for (let rep = 0; rep < reps; rep += 1) {
    const loadBefore = os.loadavg()
    const started = new Date().toISOString()
    const order = suites.map((_, k) => suites[(k + rep) % suites.length])
    for (const suite of order) {
      const { ms, intersectionSize } = round(lib, suite, server, client)
      if (intersectionSize !== N / 2)
        throw new Error(`suite ${suite}: intersection ${intersectionSize}`)
      for (const operation of OPERATIONS)
        emit({
          kind: 'time',
          backend,
          rep,
          suite,
          operation,
          N,
          ms: ms[operation],
          usPerElement: (ms[operation] * 1000) / N
        })
    }
    emit({
      kind: 'rep',
      backend,
      rep,
      order,
      started,
      node: process.version,
      sha,
      loadBefore,
      loadAfter: os.loadavg()
    })
  }
}

async function bytes([backend, modulePath, nText, suitesText]) {
  const lib = await load(backend, modulePath)
  const N = Number(nText ?? 1000)
  const serverInputs = Array.from({ length: N }, (_, i) => `element-${i}`)
  const clientInputs = Array.from({ length: N }, (_, i) => `element-${i}`)
  for (const suite of suiteList(suitesText)) {
    const server = value(lib.PsiServer.CreateWithNewKeyAndSuite(true, suite))
    const client = value(lib.PsiClient.CreateWithNewKeyAndSuite(true, suite))
    const setup = value(
      server.CreateSetupMessage(0, -1, serverInputs, lib.DataStructure.Raw)
    )
    const request = value(client.CreateRequest(clientInputs))
    const response = value(server.ProcessRequest(request))
    emit({
      kind: 'bytes',
      backend,
      suite,
      N,
      setup: describe(setupElements(setup)),
      request: describe(requestElements(request)),
      response: describe(responseElements(response)),
      setupBytesPerElement: setup.length / N,
      requestBytesPerElement: request.length / N,
      responseBytesPerElement: response.length / N,
      serverKeyBytes: Uint8Array.from(server.GetPrivateKeyBytes()).length,
      clientKeyBytes: Uint8Array.from(client.GetPrivateKeyBytes()).length,
      intersectionSize: value(client.GetIntersection(setup, response)).length
    })
    server.delete()
    client.delete()
  }
}

async function generate([backend, modulePath, dir, suiteText, nText]) {
  const lib = await load(backend, modulePath)
  const suite = Number(suiteText)
  const N = Number(nText)
  const values = Array.from({ length: N }, (_, i) => `v-${i}`)
  const server = value(lib.PsiServer.CreateWithNewKeyAndSuite(true, suite))
  const client = value(lib.PsiClient.CreateWithNewKeyAndSuite(true, suite))
  fs.mkdirSync(dir, { recursive: true })
  const write = (name, bytes) =>
    fs.writeFileSync(path.join(dir, name), Uint8Array.from(bytes))
  write('server.key', server.GetPrivateKeyBytes())
  write('client.key', client.GetPrivateKeyBytes())
  write(
    'setup.bin',
    value(server.CreateSetupMessage(0, -1, values, lib.DataStructure.Raw))
  )
  const request = value(client.CreateRequest(values))
  write('request.bin', request)
  write('response.bin', value(server.ProcessRequest(request)))
  server.delete()
  client.delete()
  emit({ kind: 'generate', backend, suite, N, dir })
}

async function memory([backend, modulePath, dir, suiteText, operation, nText]) {
  const lib = await load(backend, modulePath)
  const suite = Number(suiteText)
  const N = Number(nText)
  const read = name => new Uint8Array(fs.readFileSync(path.join(dir, name)))
  const server = value(
    lib.PsiServer.CreateFromKeyAndSuite(read('server.key'), true, suite)
  )
  const client = value(
    lib.PsiClient.CreateFromKeyAndSuite(read('client.key'), true, suite)
  )
  let call
  if (operation === 'createSetupMessage') {
    const values = Array.from({ length: N }, (_, i) => `v-${i}`)
    call = () => server.CreateSetupMessage(0, -1, values, lib.DataStructure.Raw)
  } else if (operation === 'createRequest') {
    const values = Array.from({ length: N }, (_, i) => `v-${i}`)
    call = () => client.CreateRequest(values)
  } else if (operation === 'processRequest') {
    const request = read('request.bin')
    call = () => server.ProcessRequest(request)
  } else if (operation === 'getIntersection') {
    const setup = read('setup.bin')
    const response = read('response.bin')
    call = () => client.GetIntersection(setup, response)
  } else throw new Error(`unknown operation ${operation}`)

  globalThis.gc?.()
  const wasmBeforeBytes = wasmBytes()
  beforeLastGrowth = wasmBeforeBytes
  const rssBeforeBytes = process.memoryUsage().rss
  const t0 = performance.now()
  const result = value(call())
  const ms = performance.now() - t0
  const wasmAfterBytes = wasmBytes()
  const peakRssBytes = process.resourceUsage().maxRSS * 1024
  if (operation === 'getIntersection' && result.length !== N)
    throw new Error(`intersection ${result.length}, expected ${N}`)
  const record = {
    kind: 'memory',
    backend,
    suite,
    operation,
    N,
    ms,
    node: process.version
  }
  if (backend === 'wasm')
    Object.assign(record, {
      wasmBeforeBytes,
      wasmAfterBytes,
      wasmBeforeLastGrowthBytes: beforeLastGrowth,
      bytesPerElementAbove: (wasmAfterBytes - wasmBeforeBytes) / N,
      bytesPerElementBelow: (beforeLastGrowth - wasmBeforeBytes) / N
    })
  else
    Object.assign(record, {
      rssBeforeBytes,
      peakRssBytes,
      bytesPerElement: (peakRssBytes - rssBeforeBytes) / N
    })
  emit(record)
  server.delete()
  client.delete()
}

function summarize(files) {
  const records = files.flatMap(file =>
    fs
      .readFileSync(file, 'utf8')
      .split('\n')
      .filter(line => line.startsWith('{'))
      .map(line => JSON.parse(line))
  )
  const times = records.filter(r => r.kind === 'time')
  const median = xs => {
    const s = [...xs].sort((a, b) => a - b)
    const m = s.length >> 1
    return s.length % 2 ? s[m] : (s[m - 1] + s[m]) / 2
  }
  const groups = new Map()
  for (const r of times) {
    const key = `${r.backend}|${r.suite}|${r.operation}`
    if (!groups.has(key)) groups.set(key, [])
    groups.get(key).push(r)
  }
  for (const [key, rows] of groups) {
    const [backend, suite, operation] = key.split('|')
    const ratios = rows.map(r => {
      const base = times.find(
        b =>
          b.backend === r.backend &&
          b.rep === r.rep &&
          b.suite === 0 &&
          b.operation === r.operation
      )
      return r.usPerElement / base.usPerElement
    })
    emit({
      kind: 'summary',
      backend,
      suite: Number(suite),
      operation,
      N: rows[0].N,
      reps: rows.length,
      usMedian: median(rows.map(r => r.usPerElement)),
      usMin: Math.min(...rows.map(r => r.usPerElement)),
      ratioMedian: median(ratios),
      ratioMin: Math.min(...ratios),
      ratioMax: Math.max(...ratios)
    })
  }
  for (const r of records.filter(r => r.kind === 'rep'))
    emit({
      kind: 'load',
      backend: r.backend,
      rep: r.rep,
      started: r.started,
      node: r.node,
      sha: r.sha,
      loadBefore: r.loadBefore.map(x => Number(x.toFixed(2))),
      loadAfter: r.loadAfter.map(x => Number(x.toFixed(2)))
    })
}

const [command, ...args] = process.argv.slice(2)
const commands = { time, bytes, generate, memory, summarize }
if (!commands[command]) {
  console.error('usage: curve-bench.mjs time|bytes|generate|memory|summarize')
  process.exit(2)
}
await commands[command](args)
