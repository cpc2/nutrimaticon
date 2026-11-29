#include "word-list.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <unordered_map>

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

  std::string Signature(int n) const {
    std::string sig(1, nodes[n].terminal ? 'T' : 'N');
    for (auto const& k : nodes[n].kids) {
      sig += char(k.first);
      sig.append(reinterpret_cast<const char*>(&k.second), sizeof(int));
    }
    return sig;
  }

  // Merges the nodes on the current path below depth `keep` into the
  // registry of finished subtrees (bottom up, so their children already are).
  void Minimize(size_t keep) {
    for (size_t i = path.size() - 1; i > keep; --i) {
      int child = path[i];
      std::string sig = Signature(child);
      auto found = registry.find(sig);
      if (found != registry.end()) {
        nodes[path[i - 1]].kids.back().second = found->second;
        free_nodes.push_back(child);
      } else {
        registry.emplace(std::move(sig), child);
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
  std::unordered_map<std::string, int> registry;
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
  Header const* h = static_cast<Header const*>(map);
  const size_t want = sizeof(Header) + size_t(h->node_count) * sizeof(Node) +
                      size_t(h->edge_count) * sizeof(uint32_t);
  if (memcmp(h->magic, kMagic, sizeof(kMagic)) != 0 || want != map_size ||
      h->fwd_root >= h->node_count || h->rev_root >= h->node_count) {
    *error = path + " is not a word list (or is damaged)";
    return false;
  }
  nodes = reinterpret_cast<const Node*>(static_cast<const char*>(map) + sizeof(Header));
  edges = reinterpret_cast<const uint32_t*>(nodes + h->node_count);
  fwd_root = h->fwd_root;
  rev_root = h->rev_root;
  num_entries = h->entries;
  return true;
}

bool WordList::Write(std::vector<std::vector<uint8_t>> entries,
                     std::string const& path, std::string* error) {
  std::sort(entries.begin(), entries.end());
  entries.erase(std::unique(entries.begin(), entries.end()), entries.end());

  std::vector<OutNode> nodes;
  std::vector<uint32_t> edges;
  DawgBuilder forward;
  for (auto const& e : entries) forward.Add(e);
  const uint32_t fwd_root = forward.Export(&nodes, &edges);

  for (auto& e : entries) std::reverse(e.begin(), e.end());
  std::sort(entries.begin(), entries.end());
  DawgBuilder backward;
  for (auto const& e : entries) backward.Add(e);
  const uint32_t rev_root = backward.Export(&nodes, &edges);

  Header h;
  memcpy(h.magic, kMagic, sizeof(kMagic));
  h.node_count = nodes.size();
  h.edge_count = edges.size();
  h.fwd_root = fwd_root;
  h.rev_root = rev_root;
  h.entries = entries.size();
  h.unused = 0;

  const std::string tmp = path + ".tmp";
  FILE* fp = fopen(tmp.c_str(), "wb");
  if (fp == NULL) {
    *error = "can't write " + tmp;
    return false;
  }
  bool ok = fwrite(&h, sizeof(h), 1, fp) == 1 &&
            fwrite(nodes.data(), sizeof(OutNode), nodes.size(), fp) == nodes.size() &&
            fwrite(edges.data(), sizeof(uint32_t), edges.size(), fp) == edges.size();
  ok = (fclose(fp) == 0) && ok;
  if (!ok || rename(tmp.c_str(), path.c_str()) != 0) {
    remove(tmp.c_str());
    *error = "can't write " + path;
    return false;
  }
  return true;
}
