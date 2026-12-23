// SPDX-License-Identifier: MIT
#include <Application.h>
#include <InterfaceDefs.h>
#include <stdio.h>
int main() {
 BApplication app("application/x-vnd.renku-comp-check");
 printf("composited=%d\n",is_composited_desktop());
}
