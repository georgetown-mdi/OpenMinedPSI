// Bench only: owner tags for the heap-attribution build of the WebAssembly
// module (javascript/cpp:psi_wasm_node_memtrace.js).
//
// With PSI_MEMTRACE defined, PSI_MEM_SET(tag) is a statement that makes `tag`
// the owner recorded against every allocation that follows, until the next
// PSI_MEM_SET. Without it, as every shipped target is built, it is an empty
// statement: it opens no scope and moves no destructor, so those targets'
// bytes do not change.

#ifndef PRIVATE_SET_INTERSECTION_CPP_UTIL_MEM_TAG_H_
#define PRIVATE_SET_INTERSECTION_CPP_UTIL_MEM_TAG_H_

#ifdef PSI_MEMTRACE

namespace psi_memtrace {

enum Tag : int {
  kOther = 0,
  kInputStrings,    // JS strings converted to std::vector<std::string>
  kInputCopy,       // byte arrays copied from JS into a std::string
  kParse,           // protobuf parsed from those bytes
  kPermutation,     // the Raw sorting permutation
  kEncrypt,         // per-element cipher output and its vector
  kRawCreate,       // Raw::Create: sort and copy into the container
  kRawToProto,      // Raw::ToProtobuf: the ServerSetup's repeated field
  kRawFromProto,    // Raw::CreateFromProtobuf: setup elements copied out
  kRequestProto,    // CreateRequest's repeated field
  kResponseProto,   // ProcessRequest's re-encryption and repeated field
  kIntersect,       // Raw::Intersect: pairs, sort, result
  kResultCopy,      // binding: StatusOr result copied
  kSerializeCopy,   // binding: ToSerializedJSObject's proto copies
  kSerializeBytes,  // binding: the serialized byte vector
  kOutputConvert,   // binding: result vectors converted for JS
  kDecrypt,         // per-element decryption output and its vector
  kAfter,           // engine code after its last tagged step
  kTagCount
};

extern int g_tag;

}  // namespace psi_memtrace

#define PSI_MEM_SET(tag) (::psi_memtrace::g_tag = ::psi_memtrace::tag)

#else

#define PSI_MEM_SET(tag) ((void)0)

#endif  // PSI_MEMTRACE

#endif  // PRIVATE_SET_INTERSECTION_CPP_UTIL_MEM_TAG_H_
