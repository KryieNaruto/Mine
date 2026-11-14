// 探针：打印 l3SceneVS 反射产出的顶点布局（location/binding/offset/format）。
#include <cstdio>

#include "magicblocks/primitives/batch.h"
#include "magicblocks/resources/pipeline.h"
#include "magicblocks/resources/shader_reflection.h"

namespace res = magicblocks::resources;
namespace mbp = magicblocks::primitives;

static const char* fmt_name(res::VertexFormat f) {
  switch (f) {
    case res::VertexFormat::Float: return "Float";
    case res::VertexFormat::Float2: return "Float2";
    case res::VertexFormat::Float3: return "Float3";
    case res::VertexFormat::Float4: return "Float4";
    case res::VertexFormat::UByte4Norm: return "UByte4Norm";
    case res::VertexFormat::Short2: return "Short2";
    case res::VertexFormat::Short4: return "Short4";
    case res::VertexFormat::UInt: return "UInt";
  }
  return "?";
}

int main() {
  printf("sizeof(InstanceAttribs)=%zu\n", sizeof(mbp::InstanceAttribs));
  const res::reflect::EntryKey key{"scene", "l3SceneVS", "vertex"};
  auto lay = res::reflect::make_vertex_layout(key);
  if (!lay.ok()) {
    printf("FAIL: %s\n", lay.status().message.c_str());
    return 1;
  }
  const res::VertexLayout& l = lay.value();
  printf("bindings=%zu attributes=%zu\n", l.bindings.size(), l.attributes.size());
  for (size_t i = 0; i < l.bindings.size(); ++i) {
    printf("  bind[%zu] binding=%u stride=%u instanced=%d\n", i, l.bindings[i].binding,
           l.bindings[i].stride, (int)l.bindings[i].instanced);
  }
  for (size_t i = 0; i < l.attributes.size(); ++i) {
    const auto& a = l.attributes[i];
    printf("  attr[%zu] loc=%u bind=%u off=%u fmt=%s\n", i, a.location, a.binding, a.offset,
           fmt_name(a.format));
  }
  return 0;
}
