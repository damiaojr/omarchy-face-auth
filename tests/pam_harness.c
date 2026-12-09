#include <security/pam_appl.h>
#include <security/pam_misc.h>

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <pam-service> <username>\n", argv[0]);
        return 2;
    }

    const char *service = argv[1];
    const char *user = argv[2];

    struct pam_conv conv = {
        .conv = misc_conv,
        .appdata_ptr = NULL,
    };

    pam_handle_t *pamh = NULL;
    int rc = pam_start(service, user, &conv, &pamh);
    if (rc != PAM_SUCCESS || !pamh) {
        fprintf(stderr, "pam_start(%s, %s) failed: %s (%d)\n",
                service, user, pam_strerror(pamh, rc), rc);
        return 1;
    }

    rc = pam_authenticate(pamh, 0);
    printf("pam_authenticate: %s (%d)\n", pam_strerror(pamh, rc), rc);

    if (rc == PAM_SUCCESS) {
        int acct_rc = pam_acct_mgmt(pamh, 0);
        printf("pam_acct_mgmt:    %s (%d)\n", pam_strerror(pamh, acct_rc), acct_rc);
        if (acct_rc != PAM_SUCCESS) {
            rc = acct_rc;
        }
    }

    int end_rc = pam_end(pamh, rc);
    if (end_rc != PAM_SUCCESS) {
        fprintf(stderr, "pam_end failed: %d\n", end_rc);
    }
    return (rc == PAM_SUCCESS) ? 0 : 1;
}
