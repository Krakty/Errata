__attribute__((tls_model("initial-exec"))) __thread int small2 = 5;
int get2(void) { return small2; }
