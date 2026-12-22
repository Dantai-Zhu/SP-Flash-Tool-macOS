#ifndef SPFT_SLA_CRYPTO_H
#define SPFT_SLA_CRYPTO_H

#ifdef __cplusplus
extern "C" {
#endif

// SLA DLL exports that are not declared in the legacy SLA_Challenge.h.
int DA_SLA_Challenge(void *usr_arg, const unsigned char *p_challenge_in,
                     unsigned int challenge_in_len,
                     unsigned char **pp_challenge_out,
                     unsigned int *p_challenge_out_len);
int DA_SLA_Challenge_END(void *usr_arg, unsigned char *p_challenge_out);
int SLA_Feature_Config(void);

#ifdef __cplusplus
}
#endif

#endif
