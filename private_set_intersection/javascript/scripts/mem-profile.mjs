// Bench only: one PSI operation's memory in this process, as curve-bench.mjs's
// memory command measures it, plus the split the data-path profile needs.
//
//   node --expose-gc mem-profile.mjs <backend> <module> <dir> <suite> <op> <N>
//     [log2]
//
// <dir> is a round written by `curve-bench.mjs generate`. On wasm, when the
// module exposes MemTraceStart (psi_wasm_node_memtrace.js), the tracking table
// is allocated before the memory is read, and the record carries the owner
// tags' live bytes at the last growth of the linear memory. On both backends
// the record carries process.memoryUsage() before and after the call. Prints
// one JSON line. [log2] sizes the tracking table, 2^log2 entries of 16 bytes
// (default 22).

import fs from 'node:fs'
import path from 'node:path'
import { createRequire } from 'node:module'
import { performance } from 'node:perf_hooks'

const require = createRequire(import.meta.url)

const TAGS = [
  'other',
  'inputStrings',
  'inputCopy',
  'parse',
  'permutation',
  'encrypt',
  'rawCreate',
  'rawToProto',
  'rawFromProto',
  'requestProto',
  'responseProto',
  'intersect',
  'resultCopy',
  'serializeCopy',
  'serializeBytes',
  'outputConvert',
  'decrypt',
  'after'
]

const value = ({ Value, Status }) => {
  if (Status) throw new Error(Status.Message)
  return Value
}

let wasmMemory
let beforeLastGrowth = 0
const wasmBytes = () => wasmMemory?.buffer.byteLength ?? 0

async function load(backend, modulePath) {
  if (backend === 'native') {
    const addon = { exports: {} }
    process.dlopen(addon, path.resolve(modulePath))
    return addon.exports
  }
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

const usage = () => {
  const u = process.memoryUsage()
  return {
    rss: u.rss,
    heapTotal: u.heapTotal,
    heapUsed: u.heapUsed,
    external: u.external,
    arrayBuffers: u.arrayBuffers
  }
}

function namedTags(snapshot) {
  return {
    ...snapshot,
    tags: snapshot.tags
      .filter(t => t.count !== 0 || t.requested !== 0)
      .map(t => ({ ...t, name: TAGS[t.tag] }))
  }
}

const [backend, modulePath, dir, suiteText, operation, nText, log2Text] =
  process.argv.slice(2)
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

// PSI_MEMTRACE_OFF=1 runs the instrumented module without the table, to
// check that its allocator layer alone leaves the growth unchanged.
const tracing =
  backend === 'wasm' &&
  typeof lib.MemTraceStart === 'function' &&
  process.env.PSI_MEMTRACE_OFF !== '1'
if (tracing) lib.MemTraceStart(Number(log2Text ?? 22))
globalThis.gc?.()
const wasmBeforeBytes = wasmBytes()
beforeLastGrowth = wasmBeforeBytes
const usageBefore = usage()
const t0 = performance.now()
const result = value(call())
const ms = performance.now() - t0
const trace = tracing ? lib.MemTraceStop() : undefined
const wasmAfterBytes = wasmBytes()
const peakRssBytes = process.resourceUsage().maxRSS * 1024
const usageAfter = usage()
if (operation === 'getIntersection' && result.length !== N)
  throw new Error(`intersection ${result.length}, expected ${N}`)
const record = {
  kind: 'memory',
  backend,
  module: path.basename(modulePath),
  suite,
  operation,
  N,
  ms,
  node: process.version,
  resultBytes: result.byteLength ?? result.length,
  usageBefore,
  usageAfter,
  peakRssBytes,
  bytesPerElementRss: (peakRssBytes - usageBefore.rss) / N
}
if (backend === 'wasm')
  Object.assign(record, {
    wasmBeforeBytes,
    wasmAfterBytes,
    wasmBeforeLastGrowthBytes: beforeLastGrowth,
    bytesPerElementAbove: (wasmAfterBytes - wasmBeforeBytes) / N,
    bytesPerElementBelow: (beforeLastGrowth - wasmBeforeBytes) / N
  })
if (tracing) record.log2 = Number(log2Text ?? 22)
if (trace)
  record.trace = {
    ...trace,
    base: namedTags(trace.base),
    atLastGrowth: namedTags(trace.atLastGrowth),
    end: namedTags(trace.end)
  }
console.log(JSON.stringify(record))
server.delete()
client.delete()
