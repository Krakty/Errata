/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef KERNEL_UTIL_ITERATABLE_TREAP_H
#define KERNEL_UTIL_ITERATABLE_TREAP_H


#include <stddef.h>
#include <stdint.h>

#include <util/SplayTree.h>


/*!	A treap (a binary search tree that is also a heap on a priority per
	node) with a sorted singly-linked list for cheap iteration.

	It offers the interface of IteratableSplayTree and uses the same node
	links (SplayTreeLink and a list link), so it can replace it. Unlike the
	splay tree, it does not change its shape on lookups: a lookup only reads
	the tree. That allows a lookup without the lock that serializes changes,
	provided the reader validates the result some other way (for instance
	with a sequence count that every change bumps), and the nodes are never
	freed (LookupUnlocked() follows pointers that may be stale).

	The priority of a node is a hash of its key and a per-tree seed, so the
	tree is balanced in expectation (its depth is O(log n)) regardless of the
	order of insertions, and needs no priority stored in the node.

	The definition parameter has the interface IteratableSplayTree expects:

	struct TreapDefinition {
		typedef xxx KeyType;		// an unsigned integer type
		typedef	yyy NodeType;

		static KeyType GetKey(const NodeType* node);
		static SplayTreeLink<NodeType>* GetLink(NodeType* node);
		static int Compare(const KeyType& key, const NodeType* node);
		static NodeType** GetListLink(NodeType* node);
	};
*/
template<typename Definition>
class IteratableTreap {
protected:
	typedef typename Definition::KeyType	Key;
	typedef typename Definition::NodeType	Node;
	typedef SplayTreeLink<Node>				Link;
	typedef IteratableTreap<Definition>		Tree;

public:
	class Iterator {
	public:
		Iterator()
		{
		}

		Iterator(const Iterator& other)
		{
			*this = other;
		}

		Iterator(Tree* tree)
			:
			fTree(tree)
		{
			Rewind();
		}

		Iterator(Tree* tree, Node* next)
			:
			fTree(tree),
			fCurrent(NULL),
			fNext(next)
		{
		}

		bool HasNext() const
		{
			return fNext != NULL;
		}

		Node* Next()
		{
			fCurrent = fNext;
			if (fNext != NULL)
				fNext = *Definition::GetListLink(fNext);
			return fCurrent;
		}

		Node* Current()
		{
			return fCurrent;
		}

		Node* Remove()
		{
			Node* element = fCurrent;
			if (fCurrent) {
				fTree->Remove(fCurrent);
				fCurrent = NULL;
			}
			return element;
		}

		Iterator &operator=(const Iterator &other)
		{
			fTree = other.fTree;
			fCurrent = other.fCurrent;
			fNext = other.fNext;
			return *this;
		}

		void Rewind()
		{
			fCurrent = NULL;
			fNext = fTree->fFirst;
		}

	private:
		Tree*	fTree;
		Node*	fCurrent;
		Node*	fNext;
	};

	class ConstIterator {
	public:
		ConstIterator()
		{
		}

		ConstIterator(const ConstIterator& other)
		{
			*this = other;
		}

		ConstIterator(const Tree* tree)
			:
			fTree(tree)
		{
			Rewind();
		}

		ConstIterator(const Tree* tree, Node* next)
			:
			fTree(tree),
			fNext(next)
		{
		}

		bool HasNext() const
		{
			return fNext != NULL;
		}

		Node* Next()
		{
			Node* node = fNext;
			if (fNext != NULL)
				fNext = *Definition::GetListLink(fNext);
			return node;
		}

		ConstIterator &operator=(const ConstIterator &other)
		{
			fTree = other.fTree;
			fNext = other.fNext;
			return *this;
		}

		void Rewind()
		{
			fNext = fTree->fFirst;
		}

	private:
		const Tree*	fTree;
		Node*		fNext;
	};

	IteratableTreap()
		:
		fRoot(NULL),
		fFirst(NULL),
		fSeed(_Mix((uint64_t)(uintptr_t)this))
	{
	}

	bool Insert(Node* node)
	{
		const Key key = Definition::GetKey(node);
		const uint64_t priority = _Priority(key);

		// Find the predecessor for the list, and refuse duplicates.
		Node* previous = NULL;
		for (Node* current = fRoot; current != NULL;) {
			int compare = Definition::Compare(key, current);
			if (compare == 0)
				return false;
			if (compare > 0) {
				previous = current;
				current = Definition::GetLink(current)->right;
			} else
				current = Definition::GetLink(current)->left;
		}

		// Descend as long as the nodes have a higher priority than the new
		// one: it goes in their place.
		Node** link = &fRoot;
		while (*link != NULL && _Above(*link, key, priority)) {
			if (Definition::Compare(key, *link) < 0)
				link = &Definition::GetLink(*link)->left;
			else
				link = &Definition::GetLink(*link)->right;
		}

		// Split the subtree there into the nodes less and greater than the
		// key, which become the new node's children.
		Link* nodeLink = Definition::GetLink(node);
		Node** left = &nodeLink->left;
		Node** right = &nodeLink->right;
		Node* current = *link;
		while (current != NULL) {
			if (Definition::Compare(key, current) > 0) {
				*left = current;
				left = &Definition::GetLink(current)->right;
				current = *left;
			} else {
				*right = current;
				right = &Definition::GetLink(current)->left;
				current = *right;
			}
		}
		*left = NULL;
		*right = NULL;
		*link = node;

		// Link it into the list.
		Node** previousNext = previous != NULL
			? Definition::GetListLink(previous) : &fFirst;
		*Definition::GetListLink(node) = *previousNext;
		*previousNext = node;

		return true;
	}

	Node* Remove(const Key& key)
	{
		Node* node = Lookup(key);
		if (node == NULL || !Remove(node))
			return NULL;
		return node;
	}

	bool Remove(Node* node)
	{
		const Key key = Definition::GetKey(node);

		// Find the link pointing to the node, and the last node on the way
		// that is less than the key.
		Node* previous = NULL;
		Node** link = &fRoot;
		while (*link != node) {
			if (*link == NULL)
				return false;
			if (Definition::Compare(key, *link) > 0) {
				previous = *link;
				link = &Definition::GetLink(*link)->right;
			} else
				link = &Definition::GetLink(*link)->left;
		}

		Link* nodeLink = Definition::GetLink(node);

		// The predecessor is the greatest node of the left subtree, if any.
		if (nodeLink->left != NULL) {
			previous = nodeLink->left;
			while (Node* right = Definition::GetLink(previous)->right)
				previous = right;
		}

		// Merge the subtrees into the node's place.
		Node* left = nodeLink->left;
		Node* right = nodeLink->right;
		while (left != NULL && right != NULL) {
			if (_Above(left, right)) {
				*link = left;
				link = &Definition::GetLink(left)->right;
				left = *link;
			} else {
				*link = right;
				link = &Definition::GetLink(right)->left;
				right = *link;
			}
		}
		*link = left != NULL ? left : right;

		// Unlink it from the list.
		Node** previousNext = previous != NULL
			? Definition::GetListLink(previous) : &fFirst;
		*previousNext = *Definition::GetListLink(node);

		return true;
	}

	Node* Lookup(const Key& key) const
	{
		Node* node = fRoot;
		while (node != NULL) {
			int compare = Definition::Compare(key, node);
			if (compare == 0)
				return node;
			node = compare < 0
				? Definition::GetLink(node)->left
				: Definition::GetLink(node)->right;
		}
		return NULL;
	}

	/*!	Looks up \a key without holding the lock that serializes changes to
		the tree. The tree may change meanwhile: the result may be wrong, and
		must be validated by the caller. Nodes must never be freed, and their
		links must always point to nodes or be \c NULL.
		Gives up and returns \c NULL after \a maxDepth nodes.
	*/
	Node* LookupUnlocked(const Key& key, uint32_t maxDepth) const
	{
		Node* node = *(Node* const volatile*)&fRoot;
		for (uint32_t depth = 0; node != NULL && depth < maxDepth; depth++) {
			const Key nodeKey = Definition::GetKey(node);
			if (key == nodeKey)
				return node;
			Link* link = Definition::GetLink(node);
			node = key < nodeKey
				? *(Node* volatile*)&link->left
				: *(Node* volatile*)&link->right;
		}
		return NULL;
	}

	Node* Root() const
	{
		return fRoot;
	}

	bool IsEmpty() const
	{
		return fRoot == NULL;
	}

	Node* PreviousDontSplay(const Key& key) const
	{
		Node* closestNode = NULL;
		Node* node = fRoot;
		while (node != NULL) {
			if (Definition::Compare(key, node) > 0) {
				closestNode = node;
				node = Definition::GetLink(node)->right;
			} else
				node = Definition::GetLink(node)->left;
		}

		return closestNode;
	}

	Node* FindClosest(const Key& key, bool greater, bool orEqual) const
	{
		Node* closestNode = NULL;
		Node* node = fRoot;
		while (node != NULL) {
			int compare = Definition::Compare(key, node);
			if (compare == 0 && orEqual)
				return node;

			if (greater) {
				if (compare < 0) {
					closestNode = node;
					node = Definition::GetLink(node)->left;
				} else
					node = Definition::GetLink(node)->right;
			} else {
				if (compare > 0) {
					closestNode = node;
					node = Definition::GetLink(node)->right;
				} else
					node = Definition::GetLink(node)->left;
			}
		}

		return closestNode;
	}

	Node* FindMin() const
	{
		return fFirst;
	}

	Node* FindMax() const
	{
		Node* node = fRoot;
		if (node == NULL)
			return NULL;
		while (Node* right = Definition::GetLink(node)->right)
			node = right;
		return node;
	}

	Iterator GetIterator()
	{
		return Iterator(this);
	}

	ConstIterator GetIterator() const
	{
		return ConstIterator(this);
	}

	Iterator GetIterator(const Key& key, bool greater, bool orEqual)
	{
		return Iterator(this, FindClosest(key, greater, orEqual));
	}

	ConstIterator GetIterator(const Key& key, bool greater, bool orEqual) const
	{
		return ConstIterator(this, FindClosest(key, greater, orEqual));
	}

	//! Returns the depth of the deepest node (for tests and debugging).
	uint32_t Depth() const
	{
		return _Depth(fRoot);
	}

	//! Checks the order, the heap property and the list (for tests).
	bool Check() const
	{
		Node* listNode = fFirst;
		if (!_Check(fRoot, NULL, NULL, listNode))
			return false;
		return listNode == NULL;
	}

private:
	friend class Iterator;
	friend class ConstIterator;

	static uint64_t _Mix(uint64_t value)
	{
		// a 64 bit finalizer: every input bit affects every output bit
		value ^= value >> 30;
		value *= 0xbf58476d1ce4e5b9ULL;
		value ^= value >> 27;
		value *= 0x94d049bb133111ebULL;
		value ^= value >> 31;
		return value;
	}

	uint64_t _Priority(const Key& key) const
	{
		return _Mix((uint64_t)key ^ fSeed);
	}

	//! Whether \a node belongs above a node with \a key and \a priority.
	bool _Above(Node* node, const Key& key, uint64_t priority) const
	{
		const Key nodeKey = Definition::GetKey(node);
		const uint64_t nodePriority = _Priority(nodeKey);
		return nodePriority > priority
			|| (nodePriority == priority && nodeKey < key);
	}

	bool _Above(Node* a, Node* b) const
	{
		const Key bKey = Definition::GetKey(b);
		return _Above(a, bKey, _Priority(bKey));
	}

	static uint32_t _Depth(Node* node)
	{
		if (node == NULL)
			return 0;
		uint32_t left = _Depth(Definition::GetLink(node)->left);
		uint32_t right = _Depth(Definition::GetLink(node)->right);
		return 1 + (left > right ? left : right);
	}

	bool _Check(Node* node, Node* lower, Node* upper, Node*& listNode) const
	{
		if (node == NULL)
			return true;

		const Key key = Definition::GetKey(node);
		if (lower != NULL && !(Definition::GetKey(lower) < key))
			return false;
		if (upper != NULL && !(key < Definition::GetKey(upper)))
			return false;

		Link* link = Definition::GetLink(node);
		if (link->left != NULL && _Above(link->left, node))
			return false;
		if (link->right != NULL && _Above(link->right, node))
			return false;

		if (!_Check(link->left, lower, node, listNode))
			return false;
		if (listNode != node)
			return false;
		listNode = *Definition::GetListLink(listNode);
		return _Check(link->right, node, upper, listNode);
	}

protected:
	Node*		fRoot;
	Node*		fFirst;
	uint64_t	fSeed;
};


#endif	// KERNEL_UTIL_ITERATABLE_TREAP_H
