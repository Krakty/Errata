/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #8244: the linprog LayoutOptimizer
	(used by the app_server's Stack & Tile) sized its matrices by the
	number of constraints where they have to hold one row and column per
	variable, and kept them when SetConstraints() got more constraints,
	so it read and wrote beyond its allocations.

	Runs the optimizer in a child process under the guarded heap, which
	faults on the first access beyond an allocation:
	1. more variables than constraints;
	2. SetConstraints() with more constraints, same variables;
	3. Solve().
*/


#include <OS.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

#include "LayoutOptimizer.h"
#include "LinearSpec.h"


using namespace LinearProgramming;


static int
run_optimizer()
{
	LinearSpec spec;
	const int32 kVariables = 12;
	Variable* variables[kVariables];
	for (int32 i = 0; i < kVariables; i++)
		variables[i] = spec.AddVariable();

	// a few soft constraints
	ConstraintList constraints;
	for (int32 i = 0; i < 3; i++) {
		constraints.AddItem(spec.AddConstraint(1, variables[i], kEQ,
			100 + i, 1, 1));
	}
	printf("%d variables, %d constraints\n", (int)kVariables,
		(int)constraints.CountItems());
	LayoutOptimizer optimizer(constraints, kVariables);
	if (optimizer.InitCheck() != B_OK) {
		printf("init failed\n");
		return 1;
	}

	// many more constraints
	for (int32 i = 0; i < 40; i++) {
		constraints.AddItem(spec.AddConstraint(1, variables[i % kVariables],
			-1, variables[(i + 1) % kVariables], kGE, 10, 1, 1));
	}
	printf("%d variables, %d constraints\n", (int)kVariables,
		(int)constraints.CountItems());
	optimizer.SetConstraints(constraints, kVariables);

	double values[kVariables + 64];
	for (int32 i = 0; i < kVariables + 64; i++)
		values[i] = 100;
	optimizer.Solve(values);
	printf("solved\n");
	return 0;
}


int
main(int argc, char** argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);

	if (argc > 1 && strcmp(argv[1], "--child") == 0)
		return run_optimizer();

	pid_t child = fork();
	if (child == 0) {
		setenv("LD_PRELOAD", "/boot/system/lib/libroot_debug.so", 1);
		setenv("MALLOC_DEBUG", "g", 1);
		execl(argv[0], argv[0], "--child", (char*)NULL);
		_exit(127);
	}

	// a guarded heap fault ends in the debugger: don't wait for it forever
	int status = 0;
	bigtime_t start = system_time();
	while (waitpid(child, &status, WNOHANG) == 0) {
		if (system_time() - start > 30000000) {
			kill(child, SIGKILL);
			waitpid(child, &status, 0);
			printf("FAIL: the optimizer hung, or faulted into the debugger\n");
			return 1;
		}
		snooze(100000);
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		printf("FAIL: the optimizer crashed (status %#x)\n", status);
		return 1;
	}
	printf("PASS\n");
	return 0;
}
