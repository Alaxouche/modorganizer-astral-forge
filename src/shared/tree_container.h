#pragma once

#include "directory_tree.h"
#include "shared_memory.h"
#include "treegeneration.h"

namespace usvfs::shared
{

// smart pointer to DirectoryTrees (only intended for top-level nodes). This
// will transparently switch to new shared memory regions in case they get
// reallocated
//
//
// reassign() is called from a variety of places when the current chunk of
// shared memory is full or is marked as being outdated; its job is to either
// find another chunk that may have been created by another process or to create
// a brand new one
//
//
// if there is only a single process hooked, it will slowly fill up the shared
// memory when adding files, eventually throw a bi::bad_alloc and end up in
// reassign(); a new block will be allocated, the data copied over, and the old
// block will be deallocated
//
//
// when multiple processes are involved, things are more complicated
//
// two processes A and B will start by using the same shared memory, but they
// have their own pointer to it that's local to the process (the `m_TreeMeta`
// member variable)
//
// so when process A fills up the shared memory and reallocates it, process B
// is still pointing to the old shared memory; only when process B does some
// operation that accesses the file tree will the pointer be checked and
// adjusted to point to the new shared memory
//
// in this example, when process A ran out of memory, it set `outdated` to
// `true` in the shared memory block, allocated a new one and copied the data
// over, but it did not deallocate the block because process B is still
// pointing to it
//
// when process B tries to access the block, it checks `outdated` (see get());
// if it's true, it means that it's pointing to an outdated shared memory block
// and must find the new one that process A created
//
// the new block is not necessarily the very next name, it is possible for
// process A to burn through a series of blocks quickly when adding a bunch of
// new files, and these blocks will all have been deallocated by the time
// process B tries to find the newest one
//
// so when a process sees its block as outdated, it will try to open a bunch of
// names until one exists that is not outdated; if it can't find the block
// (shouldn't happen), it will just create a new one
//
template <typename TreeT>
class TreeContainer
{
public:
  /**
   * @brief Constructor
   * @param SHMName name of the shared memory holding the tree. This should contain the
   * running number
   * @param size initial size in bytes of the container. since the tree is resized by
   * doubling this should be a power of two. 64k is supposed to be the page size on
   * windows so smaller allocations make little sense
   * @note size can't be too small. If initial allocations fail automatic growing won't
   * work
   */
  TreeContainer(const std::string& SHMName, size_t size = 64 * 1024)
      : m_TreeMeta(nullptr), m_SHMName(SHMName)
  {
    std::locale global_loc = std::locale();
    std::locale loc(global_loc, new fs::detail::utf8_codecvt_facet);
    fs::path::imbue(loc);

    // append _1 to the name if it doesn't end with _N already
    std::regex pattern(R"exp((.*_)(\d+))exp");
    std::smatch match;
    std::string shmName(m_SHMName.c_str());
    regex_match(shmName, match, pattern);

    if (match.size() != 3) {
      m_SHMName += "_1";
    }

    // creates a new memory block if this is the first process to run or attach
    // to an already existing one
    createOrOpen(m_SHMName, size);

    spdlog::get("usvfs")->info("attached to {0} with {1} nodes, size {2}", m_SHMName,
                               m_TreeMeta->tree->numNodesRecursive(),
                               byte_string(m_SHM->get_size()));
  }

  TreeContainer(const TreeContainer&)            = delete;
  TreeContainer& operator=(const TreeContainer&) = delete;

  ~TreeContainer()
  {
    if (unassign(m_SHM, m_TreeMeta)) {
      bi::shared_memory_object::remove(m_SHMName.c_str());
    }
    if (m_PendingMeta != nullptr && unassign(m_PendingSHM, m_PendingMeta)) {
      bi::shared_memory_object::remove(m_PendingName.c_str());
    }
  }

  /**
   * @return retrieve an allocator that can be used to create objects in this tree
   */
  VoidAllocatorT allocator() { return VoidAllocatorT(m_SHM->get_segment_manager()); }

  template <typename... Arguments>
  typename TreeT::DataT create(Arguments&&... args)
  {
    return TreeT::DataT(std::forward<Arguments>(args)..., allocator());
  }

  TreeT* operator->() { return get(); }

  /**
   * @return raw pointer to the managed tree
   */
  TreeT* get()
  {
    if (m_TreeMeta->outdated) {
      reassign();
    }

    return m_TreeMeta->tree.get();
  }

  /**
   * @return raw const pointer to the managed tree
   */
  const TreeT* get() const
  {
    if (m_TreeMeta->outdated) {
      // safe const_cast, TreeContainer are never created const
      const_cast<TreeContainer<TreeT>*>(this)->reassign();
    }

    return m_TreeMeta->tree.get();
  }

  const TreeT* operator->() const { return get(); }

  /**
   * @return current name of the managed shared memory
   */
  std::string shmName() const { return m_SHMName; }

  /**
   * @return name of the block the other processes are to use: the block this one
   * replaces while the new one is not published yet (see clear())
   */
  std::string publishedName() const
  {
    return m_PendingMeta != nullptr ? m_PendingName : m_SHMName;
  }

  /**
   * @return whether only this process uses the tree: it was made since the last
   * clear() or replaceWithImage(), and publish() was not called yet
   */
  bool isUnpublished() const { return m_PendingMeta != nullptr; }

  /**
   * @brief empties the tree for a new set of links. The tree is not emptied in place:
   * other processes read it at the same time, and freeing its nodes under them made
   * them copy freed nodes, which freed them a second time and broke the block's
   * allocator (an endless loop in the next clear, and an empty tree for the processes
   * started since). The links go to a new, empty block instead, which the other
   * processes do not see until publish(); until then they keep the whole previous
   * tree. A block not published yet is only used here and is emptied in place.
   **/
  void clear()
  {
    if (m_PendingMeta != nullptr || !replaceWithEmptyBlock()) {
      m_TreeMeta->tree->clear();
    }
    bumpTreeGeneration();
  }

  /**
   * @brief replaces the tree by the copy of one: a new block of size bytes, which
   * fill(address) fills with what getBuffer() gave for a block of the same size. The
   * other processes keep the tree they use until publish(), as after clear().
   * @return false, with the tree as it was, when there is no such block or fill
   * returns false
   **/
  template <typename F>
  bool replaceWithImage(size_t size, F&& fill)
  {
    if (m_TreeMeta->outdated) {
      reassign();
    }

    // the size of a block is a whole number of pages, less what boost keeps before the
    // address
    const size_t request = (size + 4095) / 4096 * 4096;
    std::string name     = m_SHMName;
    std::shared_ptr<SharedMemoryT> shm;
    for (int i = 0; i < 100 && !shm; ++i) {
      name = followupName(name);
      shm.reset(createSHM(name, request));
    }
    if (!shm || shm->get_size() != size || !fill(shm->get_address())) {
      return false;
    }

    TreeMeta* meta = shm->find<TreeMeta>("Meta").first;
    if (meta == nullptr) {
      return false;
    }
    // as they were in the process that made the copy
    meta->referenceCount = 0;
    meta->outdated       = false;
    increaseRefCount(meta);

    if (m_PendingMeta == nullptr) {
      m_PendingSHM  = m_SHM;
      m_PendingMeta = m_TreeMeta;
      m_PendingName = m_SHMName;
    } else if (unassign(m_SHM, m_TreeMeta)) {
      // a block not published yet, only used here
      bi::shared_memory_object::remove(m_SHMName.c_str());
    }

    m_SHM      = shm;
    m_TreeMeta = meta;
    m_SHMName  = name;
    bumpTreeGeneration();

    spdlog::get("usvfs")->info("{0} filled from a copy, {1} stays published",
                               m_SHMName, m_PendingName);
    return true;
  }

  /**
   * @brief makes the block filled since clear() the one of every process: the block it
   * replaces is marked outdated, so the processes using it move to the newest block the
   * next time they read the tree, and it goes once the last of them has left it
   **/
  void publish()
  {
    if (m_PendingMeta == nullptr) {
      return;
    }
    if (m_TreeMeta->outdated) {
      reassign();
    }
    m_PendingMeta->outdated = true;
    bumpTreeGeneration();
    if (unassign(m_PendingSHM, m_PendingMeta)) {
      spdlog::get("usvfs")->info("destroying {0}", m_PendingName);
      bi::shared_memory_object::remove(m_PendingName.c_str());
    }
    spdlog::get("usvfs")->info("{0} published, replacing {1}", m_SHMName,
                               m_PendingName);
    m_PendingSHM.reset();
    m_PendingMeta = nullptr;
    m_PendingName.clear();
  }

  /**
   * @brief add a new file to the tree
   *
   * @param name name of the file, expected to be relative to this directory
   * @param data the file data to attach
   * @param flags flags for this files
   * @param overwrite if true, the new leaf will overwrite an existing one that compares
   *as "equal"
   * @return pointer to the new node or a null ptr
   **/
  template <typename T>
  typename TreeT::NodePtrT addFile(const fs::path& name, const T& data,
                                   TreeFlags flags = 0, bool overwrite = true)
  {
    for (;;) {
      DecomposablePath dp(name.string());

      try {
        auto node =
            addNode(m_TreeMeta->tree.get(), dp, data, overwrite, flags, allocator());
        bumpTreeGeneration();
        return node;
      } catch (const bi::bad_alloc&) {
      }

      reassign();
    }
  }

  /**
   * @brief add a new directory to the tree
   *
   * @param name name of the file, expected to be relative to this directory
   * @param data the file data to attach
   * @param flags flags for this files
   * @param overwrite if true, the new leaf will overwrite an existing one that compares
   *as "equal"
   * @return pointer to the new node or a null ptr
   **/
  template <typename T>
  typename TreeT::NodePtrT addDirectory(const fs::path& name, const T& data,
                                        TreeFlags flags = 0, bool overwrite = true)
  {
    for (;;) {
      DecomposablePath dp(name.string());

      try {
        auto node = addNode(m_TreeMeta->tree.get(), dp, data, overwrite,
                            flags | FLAG_DIRECTORY, allocator());
        bumpTreeGeneration();
        return node;
      } catch (const bi::bad_alloc&) {
      }

      reassign();
    }
  }

  /**
   * @brief add a file directly below a node of this tree, as addFile does for the path
   * of that node and the name, without looking every component of the path up again:
   * for the many files of one directory
   *
   * @return the new node, or a null ptr if the node may be stale (the shared memory
   * was replaced, or had to grow for this file): the caller then uses addFile
   **/
  template <typename T>
  typename TreeT::NodePtrT addFileBelow(TreeT* parent, const std::string& name,
                                        const T& data, TreeFlags flags = 0,
                                        bool overwrite = true)
  {
    if (parent == nullptr || m_TreeMeta->outdated) {
      return {};
    }
    try {
      DecomposablePath dp(name);
      auto node = addNode(parent, dp, data, overwrite, flags, allocator());
      bumpTreeGeneration();
      return node;
    } catch (const bi::bad_alloc&) {
      reassign();
      return {};
    }
  }

  /**
   * @brief makes room for freeBytes more bytes at once: a block that has less free is
   * replaced by one large enough, still a power of two times the current size, so the
   * tree is copied once instead of at each doubling while it is filled
   * @return true if a new block was made
   **/
  bool reserve(size_t freeBytes)
  {
    if (m_TreeMeta->outdated) {
      reassign();
    }

    const size_t size    = m_SHM->get_size();
    const size_t freeNow = m_SHM->get_free_memory();
    const size_t used    = size - freeNow;
    // createSHM takes the size as an unsigned int
    const size_t maxSize = size_t(1) << 31;
    if (freeNow >= freeBytes || size >= maxSize) {
      return false;
    }

    size_t newSize = size * 2;
    while (newSize < maxSize && newSize - used < freeBytes) {
      newSize *= 2;
    }

    std::vector<std::string> deadSHMNames;
    createNewBlock(deadSHMNames, newSize);
    for (const std::string& name : deadSHMNames) {
      spdlog::get("usvfs")->info("destroying {0}", name);
      bi::shared_memory_object::remove(name.c_str());
    }
    return true;
  }

  /**
   * @return the size of the current block and how much of it is free
   **/
  void memoryUse(size_t& size, size_t& freeBytes) const
  {
    size      = m_SHM->get_size();
    freeBytes = m_SHM->get_free_memory();
  }

  void getBuffer(void*& buffer, size_t& bufferSize) const
  {
    buffer     = m_SHM->get_address();
    bufferSize = m_SHM->get_size();
  }

  /**
   * @brief the part of the buffer that the largest free area holds, whose content means
   * nothing: a block is made large enough for what it is to hold, and most of its end is
   * never written. Nothing else may use the tree meanwhile.
   * @return first and last offset, both 0 when there is no such area
   **/
  std::pair<size_t, size_t> unusedRange()
  {
    constexpr size_t Least = 4 * 1024 * 1024;
    const auto address     = reinterpret_cast<uintptr_t>(m_SHM->get_address());
    for (size_t n = m_SHM->get_free_memory(); n > Least; n -= n / 8) {
      // only a free area of that size can hold it; what the allocator keeps about a free
      // area is at its very ends
      const size_t wanted = n - n / 64;
      void* area          = m_SHM->allocate(wanted, std::nothrow);
      if (area != nullptr) {
        const size_t first = reinterpret_cast<uintptr_t>(area) - address;
        m_SHM->deallocate(area);
        return {first + 4096, first + wanted - 4096};
      }
    }
    return {0, 0};
  }

private:
  struct TreeMeta
  {
    TreeMeta(const typename TreeT::DataT& data, SegmentManagerT* segmentManager)
        : tree(segmentManager->construct<TreeT>(bi::anonymous_instance)(
              "", true, TreeT::NodePtrT(), data, VoidAllocatorT(segmentManager))),
          referenceCount(0),  // reference count only set on top level node
          outdated(false)
    {}

    OffsetPtrT<TreeT> tree;
    long referenceCount;
    bool outdated;
    bi::interprocess_mutex mutex;
  };

  std::string m_SHMName;
  std::shared_ptr<SharedMemoryT> m_SHM;
  TreeMeta* m_TreeMeta;

  // the block the other processes use while clear() has replaced it here and
  // publish() was not called yet; held, so it stays as it was
  std::shared_ptr<SharedMemoryT> m_PendingSHM;
  TreeMeta* m_PendingMeta = nullptr;
  std::string m_PendingName;

  // makes a new, empty block of the current size current here, keeping the current one
  // as the published block; false if no block could be made
  bool replaceWithEmptyBlock()
  {
    if (m_TreeMeta->outdated) {
      reassign();
    }

    // a name another process has taken meanwhile is skipped, as findNewerBlock skips
    // the names of blocks already gone
    std::string name   = m_SHMName;
    SharedMemoryT* shm = nullptr;
    for (int i = 0; i < 100 && shm == nullptr; ++i) {
      name = followupName(name);
      shm  = createSHM(name, m_SHM->get_size());
    }
    if (shm == nullptr) {
      spdlog::get("usvfs")->error("no new block for {0}, emptying it in place",
                                  m_SHMName);
      return false;
    }

    m_PendingSHM  = m_SHM;
    m_PendingMeta = m_TreeMeta;
    m_PendingName = m_SHMName;

    m_SHM.reset(shm);
    TreeMeta* meta =
        m_SHM->construct<TreeMeta>("Meta")(createEmpty(), m_SHM->get_segment_manager());
    if (meta == nullptr) {
      USVFS_THROW_EXCEPTION(bi::bad_alloc());
    }
    increaseRefCount(meta);
    m_TreeMeta = meta;
    m_SHMName  = name;

    spdlog::get("usvfs")->info("{0} created for new links, {1} stays published",
                               m_SHMName, m_PendingName);
    return true;
  }

  typename TreeT::DataT createEmpty()
  {
    return createDataEmpty<typename TreeT::DataT>(allocator());
  }

  template <typename T>
  TreeT* createSubNode(const VoidAllocatorT& allocator, std::string_view name,
                       unsigned long flags, const T& data)
  {
    auto* manager = allocator.get_segment_manager();

    return manager->construct<TreeT>(bi::anonymous_instance)(
        name, flags, TreeT::NodePtrT(),
        createData<typename TreeT::DataT, T>(data, allocator), manager);
  }

  typename TreeT::NodePtrT createSubPtr(TreeT* subNode)
  {
    SharedMemoryT::segment_manager* manager = m_SHM->get_segment_manager();
    return TreeT::NodePtrT(subNode, allocator(), TreeT::DeleterT(manager));
  }

  template <typename T>
  typename TreeT::NodePtrT addNode(TreeT* base, DecomposablePath& path, const T& data,
                                   bool overwrite, unsigned int flags,
                                   const VoidAllocatorT& allocator)
  {
    if (!path.peekNext()) {
      typename TreeT::NodePtrT newNode = base->node(path.current());

      if (!newNode) {
        // last name component, should be the filename
        TreeT* node       = createSubNode(allocator, path.current(), flags, data);
        newNode           = createSubPtr(node);
        newNode->m_Self   = TreeT::WeakPtrT(newNode);
        newNode->m_Parent = base->m_Self;
        base->set(StringT(path.current(), allocator), newNode);
        return newNode;
      } else if (overwrite) {
        newNode->m_Data  = createData<typename TreeT::DataT, T>(data, allocator);
        newNode->m_Flags = static_cast<usvfs::shared::TreeFlags>(flags);
        return newNode;
      } else {
        // the node is already in the tree, overwrite is false, nothing to do
        return {};
      }
    } else {
      // not last component, continue search in child node
      auto subNode = base->m_Nodes.find(path.current());

      if (subNode == base->m_Nodes.end()) {
        typename TreeT::NodePtrT newNode = createSubPtr(createSubNode(
            allocator, path.current(), FLAG_DIRECTORY | FLAG_DUMMY, createEmpty()));

        subNode =
            base->m_Nodes.emplace(StringT(path.current(), allocator), newNode).first;
        subNode->second->m_Self   = TreeT::WeakPtrT(subNode->second);
        subNode->second->m_Parent = base->m_Self;
      }

      path.next();

      return addNode(subNode->second.get().get(), path, data, overwrite, flags,
                     allocator);
    }
  }

  /**
   * @brief copy content of one tree to a different tree (in a different shared memory
   * segment
   * @param destination
   * @param reference
   * @note at the time this is called, destination needs to refer to the shm of
   * "destination" so that objects can be allocated in the new tree
   */
  void copyTree(TreeT* destination, const TreeT* reference)
  {
    VoidAllocatorT allocator = VoidAllocatorT(m_SHM->get_segment_manager());
    destination->m_Flags     = reference->m_Flags;
    dataAssign(destination->m_Data, reference->m_Data);
    destination->m_Name.assign(reference->m_Name.c_str());

    for (const auto& kv : reference->m_Nodes) {
      TreeT* newNode = createSubNode(allocator, "", true, createEmpty());
      typename TreeT::NodePtrT newNodePtr = createSubPtr(newNode);

      // need to set self BEFORE recursively copying the subtree, otherwise
      // how would we assign parent pointers?
      newNode->m_Self = newNodePtr;

      TreeT* source = reinterpret_cast<TreeT*>(kv.second.get().get());
      copyTree(newNode, source);
      destination->set(newNode->m_Name, newNodePtr);
      newNode->m_Parent = destination->m_Self;
    }
  }

  int increaseRefCount(TreeMeta* treeMeta)
  {
    bi::scoped_lock<bi::interprocess_mutex> lock(treeMeta->mutex);
    return ++treeMeta->referenceCount;
  }

  int decreaseRefCount(TreeMeta* treeMeta)
  {
    bi::scoped_lock<bi::interprocess_mutex> lock(treeMeta->mutex);
    return --treeMeta->referenceCount;
  }

  // see activateSHM() for return value
  //
  std::optional<std::string> createOrOpen(const std::string& SHMName, size_t size)
  {
    SharedMemoryT* newSHM = openSHM(SHMName);

    if (newSHM) {
      spdlog::get("usvfs")->info("{} opened in process {}", SHMName,
                                 ::GetCurrentProcessId());
    } else {
      newSHM = createSHM(SHMName, size);

      if (newSHM) {
        spdlog::get("usvfs")->info("{} created in process {}", SHMName,
                                   ::GetCurrentProcessId());
      }
    }

    if (!newSHM) {
      spdlog::get("usvfs")->error("failed to create or open {} in process {}", SHMName,
                                  ::GetCurrentProcessId());

      throw std::exception("no shm instance");
    }

    return activateSHM(newSHM, SHMName);
  }

  // see activateSHM() for return value
  //
  SharedMemoryT* createSHM(const std::string& SHMName, size_t size)
  {
    try {
      return new SharedMemoryT(bi::create_only, SHMName.c_str(),
                               static_cast<unsigned int>(size));
    } catch (const bi::interprocess_exception&) {
    }

    return nullptr;
  }

  // see activateSHM() for return value
  //
  SharedMemoryT* openSHM(const std::string& SHMName)
  {
    try {
      return new SharedMemoryT(bi::open_only, SHMName.c_str());
    } catch (const bi::interprocess_exception&) {
    }

    return nullptr;
  }

  // makes the given shm current, returns the name of the previous shm block
  // if it is now unused and must be destroyed; if the block is still used by
  // another process, returns empty
  //
  // see reassign()
  //
  std::optional<std::string> activateSHM(SharedMemoryT* shm, const std::string& SHMName)
  {
    std::shared_ptr<SharedMemoryT> oldSHM = m_SHM;

    m_SHM.reset(shm);
    std::pair<TreeMeta*, SharedMemoryT::size_type> res = m_SHM->find<TreeMeta>("Meta");

    if (res.first == nullptr) {
      res.first = m_SHM->construct<TreeMeta>("Meta")(createEmpty(),
                                                     m_SHM->get_segment_manager());
      if (res.first == nullptr) {
        USVFS_THROW_EXCEPTION(bi::bad_alloc());
      }
      if (m_TreeMeta != nullptr) {
        copyTree(res.first->tree.get(), m_TreeMeta->tree.get());
      }
    }

    increaseRefCount(res.first);

    std::optional<std::string> deadSHMName;

    if (oldSHM.get() != nullptr) {
      const bool lastUser = unassign(oldSHM, m_TreeMeta);
      if (lastUser) {
        deadSHMName = m_SHMName;
      }
    }

    m_TreeMeta = res.first;
    m_SHMName  = SHMName;

    return deadSHMName;
  }

  static std::string followupName(const std::string& currentName)
  {
    std::regex pattern(R"exp((.*_)(\d+))exp");
    std::smatch match;
    regex_match(currentName, match, pattern);

    if (match.size() != 3) {
      USVFS_THROW_EXCEPTION(usage_error() << ex_msg("shared memory name invalid"));
    }

    const int count = boost::lexical_cast<int>(match[2]);
    return match[1].str() + std::to_string(count + 1);
  }

  bool unassign(const std::shared_ptr<SharedMemoryT>& shm, TreeMeta* tree)
  {
    if (tree == nullptr) {
      return true;
    }

    // The tree of a block that is left by its last process is not destroyed node by
    // node: the block itself goes, and with it all it holds (nothing in it refers to
    // another block or holds a system object). Destroying it took seconds for a large
    // setup, spent by whichever process left the block last, inside one of its calls.
    return decreaseRefCount(tree) == 0;
  }

  // re-entrancy: every time a process switches to a new shared memory block, it
  // will know whether it was the last process to have a handle to it; when that
  // happens, the block will be destroyed to avoid leaking it
  //
  // destroying these blocks is somewhat dangerous: it ends up in boost, which
  // will try to access the filesystem to see if the name of the shared memory
  // corresponds to a file on the drive, which can call hooked functions and end
  // up right back here
  //
  // (note that in usvfs, only the shared memory for the log file uses a real
  // file on the filesystem, see shmlogger.cpp; all the tree stuff uses
  // anonymous, memory mapped files that live in the Windows pagefile)
  //
  // so the old blocks can be destroyed, but only after all the shenanigans with
  // finding the correct shared memory block are over and `m_TreeMeta` points to
  // a valid block, so all the names of the dead shared memory blocks are kept
  // in a vector and deallocated at the very end
  //
  void reassign()
  {
    // list of all the shared memory blocks that are now unused and can be
    // destroyed
    std::vector<std::string> deadSHMNames;

    if (m_TreeMeta->outdated) {
      // this block was marked as outdated, which should only happen when
      // another process has ran out of memory and started allocating blocks
      // with higher numbers

      spdlog::get("usvfs")->info("tree {0} is outdated, looking for another one",
                                 m_SHMName);

      if (findNewerBlock(deadSHMNames)) {
        // the new block was found and activated
        return;
      }
    } else {
      // this block isn't outdated, so reassign() was called because a bad_alloc
      // exception was thrown
      spdlog::get("usvfs")->info(
          "ran out of memory in tree {0}, will create another one", m_SHMName);
    }

    // either the block is full or it's outdated, but no higher block was found;
    // just create a new one

    createNewBlock(deadSHMNames);

    // remove the old shared memory blocks; this can be recursive and call
    // reassign() again, but it's safe at this point
    for (const std::string& name : deadSHMNames) {
      spdlog::get("usvfs")->info("destroying {0}", name);
      bi::shared_memory_object::remove(name.c_str());
    }
  }

  // tries a series of shm names above the current one in the hope of finding
  // the most recent one
  //
  // if the new block was found and activated correctly, returns true
  //
  // when findNewerBlock() returns false, this container will either still be
  // pointing to the same, outdated block as it started with, or it might have
  // moved up to another outdated block, but it will always be pointing to
  // a valid block in memory
  //
  bool findNewerBlock(std::vector<std::string>& deadSHMNames)
  {
    // how many blocks are checked above the current one; it's unlikely there
    // will ever be more than 15 to 20 blocks allocated, but this is high
    // because it's really the only way to keep processes connected to the same
    // shm block, so processes must not fail to find the next one
    constexpr int Tries = 100;

    std::string nextName = m_SHMName;

    for (int i = 0; i < Tries; ++i) {
      // the shm name is something like "mod_organizer_3", which becomes
      // "mod_organizer_4"
      nextName = followupName(nextName);
      spdlog::get("usvfs")->info("opening {0}", nextName);

      // open the shm, see if it exists
      SharedMemoryT* shm = openSHM(nextName);

      if (!shm) {
        // this is not necessarily an error, another process might have created
        // a bunch of blocks and destroyed them before this process had a chance
        // to see them, so just keep going
        spdlog::get("usvfs")->info("{0} doesn't exist", nextName);
        continue;
      }

      spdlog::get("usvfs")->info("{0} exists, activating", nextName);
      const auto deadSHMName = activateSHM(shm, nextName);

      // if this process was the last user of the previous block, it must be
      // deallocated, but only after this whole thing is finished, because it
      // can end up calling reassign() again
      if (deadSHMName) {
        spdlog::get("usvfs")->info("will destroy {0}", *deadSHMName);
        deadSHMNames.push_back(*deadSHMName);
      }

      // another process might have already created this block, run out of
      // memory and created more, so make sure to only stop when finding a block
      // that's not outdated
      if (m_TreeMeta->outdated) {
        spdlog::get("usvfs")->info("{0} is also outdated", nextName);
      } else {
        // shm opened correctly, activated and not outdated, done
        spdlog::get("usvfs")->info("{0} not outdated, taking it, size now {1}",
                                   nextName, byte_string(m_SHM->get_size()));

        return true;
      }
    }

    // this block is outdated, but no other valid block was found above; this
    // shouldn't happen, but just create a new block to make sure programs can
    // still run

    spdlog::get("usvfs")->error(
        "found no existing tree above {0}, will create a new one", m_SHMName);

    return false;
  }

  // creates a new block and activates it, throws on failure; twice the current size
  // unless a size is given
  //
  void createNewBlock(std::vector<std::string>& deadSHMNames, size_t size = 0)
  {
    // the current block is now considered stale, so make sure other processes
    // are aware of it and try to find the new block
    //
    // todo: there really should be some synchronization here, another process
    //       can pick up this flag before the next block has been created
    m_TreeMeta->outdated = true;

    // the shm name is something like "mod_organizer_3", which becomes
    // "mod_organizer_4"
    const std::string nextName = followupName(m_SHMName);
    spdlog::get("usvfs")->info("creating {0}", nextName);

    SharedMemoryT* shm = createSHM(nextName, size != 0 ? size : m_SHM->get_size() * 2);

    if (!shm) {
      // this shouldn't happen
      spdlog::get("usvfs")->error("failed to create {0}", nextName);
      throw std::exception("cannot create block");
    }

    spdlog::get("usvfs")->info("{0} created, activating", nextName);
    const auto deadSHMName = activateSHM(shm, nextName);

    // if this process was the last user of the previous block, it must be
    // deallocated, but only after this whole thing is finished, because it
    // can end up calling reassign() again
    if (deadSHMName) {
      spdlog::get("usvfs")->info("will destroy {0}", *deadSHMName);
      deadSHMNames.push_back(*deadSHMName);
    }

    spdlog::get("usvfs")->info("tree {0} size now {1}", m_SHMName,
                               byte_string(m_SHM->get_size()));
  }
};

}  // namespace usvfs::shared
