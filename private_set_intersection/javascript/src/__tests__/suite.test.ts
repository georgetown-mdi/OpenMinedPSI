import * as fs from 'fs'
import * as path from 'path'
import type * as psi from 'psi_'
import psiWasm from 'psi_wasm_node'
import { Request, Response, ServerSetup } from '../implementation/proto/psi_pb'

// The raw module surface, with suites picked by id: 0 P-256 SHA-256 (the
// default), 1 P-256 SSWU, 2 P-384 SSWU, 3 ristretto255 (not built).
const nativeAddonPath =
  process.env.PSI_NATIVE_ADDON ??
  path.resolve(
    __dirname,
    '../../../../bazel-bin/private_set_intersection/napi/psi_native.node'
  )
const haveNative = fs.existsSync(nativeAddonPath)

const loadNative = async (): Promise<psi.Library> => {
  const addon = { exports: {} }
  process.dlopen(addon, nativeAddonPath)
  return addon.exports as psi.Library
}

// Alcove's packages/core/test/vectors/psi-engine-wire-vectors.json, copied.
type WireVectors = {
  readonly createSetupMessage: {
    readonly fpr: number
    readonly numClientInputs: number
  }
  readonly serverKeyHex: string
  readonly clientKeyHex: string
  readonly serverInputs: readonly string[]
  readonly clientInputs: readonly string[]
  readonly setupMessageHex: string
  readonly requestHex: string
  readonly responseHex: string
}
const vectors: WireVectors = JSON.parse(
  fs.readFileSync(
    path.join(__dirname, 'fixtures', 'psi-engine-wire-vectors.json'),
    'utf8'
  )
)

const fromHex = (hex: string): Uint8Array =>
  Uint8Array.from(Buffer.from(hex, 'hex'))
const toHex = (bytes: ArrayLike<number>): string =>
  Buffer.from(Uint8Array.from(bytes)).toString('hex')

type RawResult<T> = {
  readonly Value: T
  readonly Status?: { readonly Message: string } | null
}

const value = <T>(result: RawResult<T>): T => {
  if (result.Status) throw new Error(result.Status.Message)
  return result.Value
}

// A serialized message: the raw module returns a Uint8Array.
const bytes = (result: RawResult<unknown>): Uint8Array =>
  value(result) as Uint8Array

const backends: Array<[string, () => Promise<psi.Library>, boolean]> = [
  ['wasm', psiWasm, true],
  ['native', loadNative, haveNative || !!process.env.PSI_REQUIRE_NATIVE]
]

describe.each(backends)('Cipher suites (%s)', (_name, load, enabled) => {
  const run = enabled ? test : test.skip
  let lib: psi.Library
  beforeAll(async () => {
    if (enabled) lib = await load()
  })

  type Factories = {
    readonly server: (key: Uint8Array) => RawResult<psi.Server>
    readonly client: (key: Uint8Array) => RawResult<psi.Client>
  }
  const wireCases: Array<[string, () => Factories]> = [
    [
      'default factories',
      () => ({
        server: key => lib.PsiServer.CreateFromKey(key, true),
        client: key => lib.PsiClient.CreateFromKey(key, true)
      })
    ],
    [
      'suite 0',
      () => ({
        server: key => lib.PsiServer.CreateFromKeyAndSuite(key, true, 0),
        client: key => lib.PsiClient.CreateFromKeyAndSuite(key, true, 0)
      })
    ]
  ]

  describe.each(wireCases)('P-256 wire vectors, %s', (_case, factories) => {
    run('reproduce setup, request and response bytes', () => {
      const { server: makeServer, client: makeClient } = factories()
      const server = value(makeServer(fromHex(vectors.serverKeyHex)))
      const client = value(makeClient(fromHex(vectors.clientKeyHex)))
      try {
        const setup = bytes(
          server.CreateSetupMessage(
            vectors.createSetupMessage.fpr,
            vectors.createSetupMessage.numClientInputs,
            vectors.serverInputs,
            lib.DataStructure.Raw
          )
        )
        expect(toHex(setup)).toBe(vectors.setupMessageHex)

        const request = bytes(client.CreateRequest(vectors.clientInputs))
        expect(toHex(request)).toBe(vectors.requestHex)

        const response = bytes(
          server.ProcessRequest(fromHex(vectors.requestHex))
        )
        expect(toHex(response)).toBe(vectors.responseHex)
      } finally {
        server.delete()
        client.delete()
      }
    })
  })

  run('P-384 round trip has 49-byte elements and a 48-byte key', () => {
    const server = value(lib.PsiServer.CreateWithNewKeyAndSuite(true, 2))
    const client = value(lib.PsiClient.CreateWithNewKeyAndSuite(true, 2))
    try {
      expect(Uint8Array.from(server.GetPrivateKeyBytes()).length).toBe(48)
      expect(Uint8Array.from(client.GetPrivateKeyBytes()).length).toBe(48)

      const serverInputs = Array.from({ length: 64 }, (_, i) => `Element ${i}`)
      const clientInputs = Array.from(
        { length: 32 },
        (_, i) => `Element ${2 * i}`
      )
      const setupBytes = bytes(
        server.CreateSetupMessage(0, -1, serverInputs, lib.DataStructure.Raw)
      )
      const requestBytes = bytes(client.CreateRequest(clientInputs))
      const responseBytes = bytes(server.ProcessRequest(requestBytes))

      const elements = [
        ...ServerSetup.deserializeBinary(setupBytes)
          .getRaw()!
          .getEncryptedElementsList_asU8(),
        ...Request.deserializeBinary(
          requestBytes
        ).getEncryptedElementsList_asU8(),
        ...Response.deserializeBinary(
          responseBytes
        ).getEncryptedElementsList_asU8()
      ]
      expect(elements).toHaveLength(64 + 32 + 32)
      for (const element of elements) {
        expect(element.length).toBe(49)
        expect([2, 3]).toContain(element[0])
      }

      const intersection = value<number[]>(
        client.GetIntersection(setupBytes, responseBytes)
      )
      expect(Array.from(intersection).sort((a, b) => a - b)).toEqual(
        Array.from({ length: 32 }, (_, i) => i)
      )
    } finally {
      server.delete()
      client.delete()
    }
  })

  run('refuses a P-256 request on a P-384 server', () => {
    const server = value(lib.PsiServer.CreateWithNewKeyAndSuite(true, 2))
    const client = value(lib.PsiClient.CreateWithNewKeyAndSuite(true, 0))
    try {
      const request = bytes(client.CreateRequest(['a', 'b']))
      expect(server.ProcessRequest(request).Status).toBeTruthy()
    } finally {
      server.delete()
      client.delete()
    }
  })

  run('refuses an unknown or unbuilt suite id', () => {
    for (const id of [-1, 4, 3]) {
      expect(
        lib.PsiServer.CreateWithNewKeyAndSuite(true, id).Status
      ).toBeTruthy()
      expect(
        lib.PsiClient.CreateWithNewKeyAndSuite(true, id).Status
      ).toBeTruthy()
      expect(
        lib.PsiServer.CreateFromKeyAndSuite(
          new Uint8Array(32).fill(1),
          true,
          id
        ).Status
      ).toBeTruthy()
      expect(
        lib.PsiClient.CreateFromKeyAndSuite(
          new Uint8Array(32).fill(1),
          true,
          id
        ).Status
      ).toBeTruthy()
    }
  })
})
