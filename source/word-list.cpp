#include "word-list.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace {

const char kMagic[8] = {'N', 'M', 'L', 'I', 'S', 'T', '1', '\n'};

struct Header {
  char magic[8];
  uint32_t node_count, edge_count, fwd_root, rev_root, entries, unused;
};

struct OutNode {
  uint64_t mask;
  uint32_t first, unused;
};

// Builds a minimal DAWG from entries added in sorted order (Daciuk et al.,
// "Incremental construction of minimal acyclic finite-state automata"):
// after each entry, the part of the previous one that won't change is
// merged with an identical existing subtree, if there is one.
class DawgBuilder {
 public:
  DawgBuilder() { path.push_back(NewNode()); }

  void Add(std::vector<uint8_t> const& entry) {
    size_t common = 0;
    while (common < entry.size() && common < prev.size() &&
           entry[common] == prev[common])
      ++common;
    if (common == entry.size() && common == prev.size()) return;  // duplicate
    Minimize(common);
    for (size_t i = common; i < entry.size(); ++i) {
      int node = NewNode();
      nodes[path.back()].kids.push_back({entry[i], node});
      path.push_back(node);
    }
    nodes[path.back()].terminal = true;
    prev = entry;
  }

  // Finishes the tree and appends it to the output; returns its root.
  uint32_t Export(std::vector<OutNode>* out_nodes,
                  std::vector<uint32_t>* out_edges) {
    Minimize(0);
    std::unordered_map<int, uint32_t> done;
    return ExportNode(path[0], &done, out_nodes, out_edges);
  }

 private:
  struct Node {
    bool terminal = false;
    std::vector<std::pair<uint8_t, int>> kids;  // (letter, node), sorted
  };

  int NewNode() {
    if (!free_nodes.empty()) {
      int n = free_nodes.back();
      free_nodes.pop_back();
      nodes[n] = Node();
      return n;
    }
    nodes.emplace_back();
    return nodes.size() - 1;
  }

  // (The registry holds node ids, hashed and compared by what the nodes
  // are, so that big lists don't need a copy of each node as its key.)
  struct NodeHash {
    std::vector<Node> const* nodes;
    size_t operator()(int n) const {
      Node const& node = (*nodes)[n];
      uint64_t h = node.terminal ? 0x9e3779b97f4a7c15ULL : 0x6a09e667f3bcc909ULL;
      for (auto const& k : node.kids) {
        h ^= (uint64_t(k.first) << 32) | uint32_t(k.second);
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 29;
      }
      return h;
    }
  };
  struct NodeEq {
    std::vector<Node> const* nodes;
    bool operator()(int a, int b) const {
      return (*nodes)[a].terminal == (*nodes)[b].terminal &&
             (*nodes)[a].kids == (*nodes)[b].kids;
    }
  };

  // Merges the nodes on the current path below depth `keep` into the
  // registry of finished subtrees (bottom up, so their children already are).
  void Minimize(size_t keep) {
    for (size_t i = path.size() - 1; i > keep; --i) {
      int child = path[i];
      auto found = registry.find(child);
      if (found != registry.end()) {
        nodes[path[i - 1]].kids.back().second = *found;
        free_nodes.push_back(child);
      } else {
        nodes[child].kids.shrink_to_fit();
        registry.insert(child);
      }
    }
    path.resize(keep + 1);
  }

  uint32_t ExportNode(int n, std::unordered_map<int, uint32_t>* done,
                      std::vector<OutNode>* out_nodes,
                      std::vector<uint32_t>* out_edges) {
    auto found = done->find(n);
    if (found != done->end()) return found->second;
    // Children first, so this node's edges are contiguous.
    std::vector<uint32_t> kids;
    uint64_t mask = nodes[n].terminal ? uint64_t(1) << 63 : 0;
    for (auto const& k : nodes[n].kids) {
      kids.push_back(ExportNode(k.second, done, out_nodes, out_edges));
      mask |= uint64_t(1) << k.first;
    }
    OutNode out = {mask, uint32_t(out_edges->size()), 0};
    out_edges->insert(out_edges->end(), kids.begin(), kids.end());
    out_nodes->push_back(out);
    uint32_t id = out_nodes->size() - 1;
    (*done)[n] = id;
    return id;
  }

  std::vector<Node> nodes;
  std::vector<int> free_nodes;
  std::unordered_set<int, NodeHash, NodeEq> registry{
      1024, NodeHash{&nodes}, NodeEq{&nodes}};
  std::vector<int> path;  // nodes along the last entry, from the root
  std::vector<uint8_t> prev;
};

}  // namespace

WordList::~WordList() {
  if (map != nullptr) munmap(map, map_size);
}

bool WordList::Open(std::string const& path, std::string* error) {
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    *error = "can't open " + path;
    return false;
  }
  struct stat st;
  if (fstat(fd, &st) != 0 || size_t(st.st_size) < sizeof(Header)) {
    close(fd);
    *error = path + " is not a word list";
    return false;
  }
  map_size = st.st_size;
  map = mmap(nullptr, map_size, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (map == MAP_FAILED) {
    map = nullptr;
    *error = "can't map " + path;
    return false;
  }
  if (!Init(static_cast<const char*>(map), map_size)) {
    *error = path + " is not a word list (or is damaged)";
    return false;
  }
  return true;
}

bool WordList::Init(const char* data, size_t size) {
  Header const* h = reinterpret_cast<Header const*>(data);
  const size_t want = sizeof(Header) + size_t(h->node_count) * sizeof(Node) +
                      size_t(h->edge_count) * sizeof(uint32_t);
  if (memcmp(h->magic, kMagic, sizeof(kMagic)) != 0 || want != size ||
      h->fwd_root >= h->node_count || h->rev_root >= h->node_count)
    return false;
  nodes = reinterpret_cast<const Node*>(data + sizeof(Header));
  edges = reinterpret_cast<const uint32_t*>(nodes + h->node_count);
  fwd_root = h->fwd_root;
  rev_root = h->rev_root;
  num_entries = h->entries;
  return true;
}

void WordList::Build(std::vector<std::vector<uint8_t>> entries) {
  owned = Image(std::move(entries));
  Init(owned.data(), owned.size());
}

bool WordList::Write(std::vector<std::vector<uint8_t>> entries,
                     std::string const& path, std::string* error) {
  const std::vector<char> image = Image(std::move(entries));
  const std::string tmp = path + ".tmp";
  FILE* fp = fopen(tmp.c_str(), "wb");
  if (fp == NULL) {
    *error = "can't write " + tmp;
    return false;
  }
  bool ok = fwrite(image.data(), 1, image.size(), fp) == image.size();
  ok = (fclose(fp) == 0) && ok;
  if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
    remove(tmp.c_str());
    *error = "can't write " + path;
    return false;
  }
  return true;
}

std::vector<char> WordList::Image(std::vector<std::vector<uint8_t>> entries) {
  std::sort(entries.begin(), entries.end());
  entries.erase(std::unique(entries.begin(), entries.end()), entries.end());

  std::vector<OutNode> nodes;
  std::vector<uint32_t> edges;
  uint32_t fwd_root, rev_root;
  {  // (Each builder is freed when done, for big lists.)
    DawgBuilder forward;
    for (auto const& e : entries) forward.Add(e);
    fwd_root = forward.Export(&nodes, &edges);
  }
  for (auto& e : entries) std::reverse(e.begin(), e.end());
  std::sort(entries.begin(), entries.end());
  {
    DawgBuilder backward;
    for (auto const& e : entries) backward.Add(e);
    rev_root = backward.Export(&nodes, &edges);
  }
  const size_t num_entries = entries.size();
  entries.clear();
  entries.shrink_to_fit();

  Header h;
  memcpy(h.magic, kMagic, sizeof(kMagic));
  h.node_count = nodes.size();
  h.edge_count = edges.size();
  h.fwd_root = fwd_root;
  h.rev_root = rev_root;
  h.entries = num_entries;
  h.unused = 0;

  std::vector<char> image(sizeof(h) + nodes.size() * sizeof(OutNode) +
                          edges.size() * sizeof(uint32_t));
  char* p = image.data();
  memcpy(p, &h, sizeof(h));
  p += sizeof(h);
  if (!nodes.empty()) memcpy(p, nodes.data(), nodes.size() * sizeof(OutNode));
  p += nodes.size() * sizeof(OutNode);
  if (!edges.empty()) memcpy(p, edges.data(), edges.size() * sizeof(uint32_t));
  return image;
}
