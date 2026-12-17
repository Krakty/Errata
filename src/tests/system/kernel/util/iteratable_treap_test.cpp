/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Checks IteratableTreap (the tree of a VMCache's pages) against std::set:
	insertion, removal (also while iterating), lookups with and without the
	lock, FindClosest(), the order of the list, the heap property, and the
	depth after sequential and random insertions. It can also be built for
	the host:
	g++ -I headers/private -o iteratable_treap_test iteratable_treap_test.cpp
*/
#include <stdio.h>
#include <stdlib.h>

#include <iterator>
#include <set>
#include <utility>
#include <vector>

#include <util/IteratableTreap.h>

struct N {
	unsigned long key;
	SplayTreeLink<N> link;
	N* next;
};

struct Def {
	typedef unsigned long KeyType;
	typedef N NodeType;
	static KeyType GetKey(const N* n) { return n->key; }
	static SplayTreeLink<N>* GetLink(N* n) { return &n->link; }
	static int Compare(KeyType k, const N* n)
		{ return k == n->key ? 0 : (k < n->key ? -1 : 1); }
	static N** GetListLink(N* n) { return &n->next; }
};

typedef IteratableTreap<Def> Tree;

static int fail(const char* what, unsigned long a = 0)
{
	printf("FAIL %s %lu\n", what, a);
	exit(1);
}

int main()
{
	const unsigned long kMax = 20000;
	std::vector<N> nodes(kMax);
	for (unsigned long i = 0; i < kMax; i++)
		nodes[i].key = i;
	Tree tree;
	std::set<unsigned long> ref;
	srand(1);

	// sequential insert -> depth should stay logarithmic
	for (unsigned long i = 0; i < kMax; i++) {
		if (!tree.Insert(&nodes[i])) fail("insert seq", i);
		ref.insert(i);
	}
	if (!tree.Check()) fail("check seq");
	printf("sequential %lu: depth %u\n", kMax, tree.Depth());
	if (tree.Insert(&nodes[5])) fail("dup insert");

	for (int round = 0; round < 400000; round++) {
		unsigned long k = rand() % kMax;
		int op = rand() % 3;
		if (op == 0) {
			bool had = ref.count(k);
			bool ok = tree.Insert(&nodes[k]);
			if (ok == had) fail("insert result", k);
			ref.insert(k);
		} else if (op == 1) {
			bool had = ref.count(k);
			bool ok = had ? tree.Remove(&nodes[k]) : tree.Remove(k) != NULL;
			if (ok != had) fail("remove result", k);
			ref.erase(k);
		} else {
			N* n = tree.Lookup(k);
			if ((n != NULL) != (ref.count(k) != 0)) fail("lookup", k);
			if (n != tree.LookupUnlocked(k, 1000)) fail("unlocked", k);
			// FindClosest
			auto it = ref.lower_bound(k);
			N* c = tree.FindClosest(k, true, true);
			if ((it == ref.end()) != (c == NULL) || (c && c->key != *it))
				fail("closest ge", k);
			it = ref.upper_bound(k);
			c = tree.FindClosest(k, true, false);
			if ((it == ref.end()) != (c == NULL) || (c && c->key != *it))
				fail("closest gt", k);
			it = ref.lower_bound(k);
			N* p = tree.PreviousDontSplay(k);
			if ((it == ref.begin()) != (p == NULL)
				|| (p && p->key != *std::prev(it)))
				fail("previous", k);
			c = tree.FindClosest(k, false, true);
			auto ub = ref.upper_bound(k);
			if ((ub == ref.begin()) != (c == NULL)
				|| (c && c->key != *std::prev(ub)))
				fail("closest le", k);
		}
		if (round % 20000 == 0) {
			if (!tree.Check()) fail("check", round);
			// iteration
			Tree::Iterator iter = tree.GetIterator();
			auto r = ref.begin();
			while (N* n = iter.Next()) {
				if (r == ref.end() || n->key != *r) fail("iter", round);
				++r;
			}
			if (r != ref.end()) fail("iter end", round);
			if (!ref.empty() && (tree.FindMin()->key != *ref.begin()
					|| tree.FindMax()->key != *ref.rbegin()))
				fail("minmax", round);
		}
	}
	if (!tree.Check()) fail("check end");
	printf("random: %zu nodes, depth %u\n", ref.size(), tree.Depth());

	// removal while iterating
	Tree::Iterator iter = tree.GetIterator();
	while (N* n = iter.Next()) {
		if (n->key % 2 == 0) {
			tree.Remove(n);
			ref.erase(n->key);
		}
	}
	if (!tree.Check()) fail("check after iter remove");
	while (N* n = tree.Root())
		tree.Remove(n);
	if (!tree.IsEmpty() || tree.FindMin() != NULL) fail("empty");

	// copy/swap semantics
	Tree a, b;
	for (unsigned long i = 0; i < 1000; i++) a.Insert(&nodes[i]);
	std::swap(a, b);
	if (!a.IsEmpty() || !b.Check() || b.Lookup(500) != &nodes[500]) fail("swap");

	printf("PASS\n");
	return 0;
}
