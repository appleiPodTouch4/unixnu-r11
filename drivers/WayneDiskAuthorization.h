#ifndef WAYNE_DISK_AUTHORIZATION_H
#define WAYNE_DISK_AUTHORIZATION_H

/* Immutable, little-endian, same-boot authorization. The consuming kernel must
 * check CRC and the exact nonzero run_id passed to its own boot arguments.
 * No firmware pointers are exported. Unknown CID is explicit, never invented.
 */
#define WAYNE_DISK_AUTH_PA       0xA0080000ull
#define WAYNE_DISK_AUTH_MAGIC    0x4C414457u /* "WDAL" */
#define WAYNE_DISK_AUTH_VERSION  1u
#define WAYNE_DISK_AUTH_BYTES    256u

#define WAYNE_DISK_AUTH_CARD_GPT_VALID    0x00000001u
#define WAYNE_DISK_AUTH_WINDOW_GPT_VALID  0x00000002u
#define WAYNE_DISK_AUTH_PAYLOAD_FAT_VALID 0x00000004u
#define WAYNE_DISK_AUTH_RANGE_VALID       0x00000008u
#define WAYNE_DISK_AUTH_CID_UNKNOWN       0x80000000u

typedef struct {
  unsigned int magic;
  unsigned int version;
  unsigned int bytes;
  unsigned int crc32; /* IEEE CRC32 over bytes, with this field set to zero. */
  unsigned int run_id;
  unsigned int flags;
  unsigned int block_bytes;
  unsigned int cid_bytes; /* 0 while CID is unknown; cid[] is then all zero. */
  unsigned long long card_sector_count;
  unsigned long long userdata_start_card_lba;
  unsigned long long userdata_sector_count;
  unsigned long long window_start_card_lba;
  unsigned long long window_sector_count;
  unsigned long long log_start_card_lba;
  unsigned long long log_sector_count;
  unsigned long long payload_byte_count;
  unsigned int card_primary_header_crc;
  unsigned int card_backup_header_crc;
  unsigned int card_primary_table_crc;
  unsigned int card_backup_table_crc;
  unsigned int window_primary_header_crc;
  unsigned int window_backup_header_crc;
  unsigned int window_primary_table_crc;
  unsigned int window_backup_table_crc;
  unsigned char card_disk_guid[16];
  unsigned char userdata_partition_guid[16];
  unsigned char window_disk_guid[16];
  unsigned char cid[16];
  unsigned int reserved[16];
} WayneDiskAuthorization;

typedef char WayneDiskAuthorizationSizeCheck[
  sizeof(WayneDiskAuthorization) == WAYNE_DISK_AUTH_BYTES ? 1 : -1];

#if defined(EFIAPI)
/* Only reads BlockIo. Writes the checked descriptor to reserved RAM and outAuth;
 * the caller may separately save outAuth as AUTH.BIN using its proven writer.
 */
EFI_STATUS EFIAPI AuthorizeDisk(unsigned int run_id, EFI_BOOT_SERVICES *services,
                              EFI_SYSTEM_TABLE *system_table, void *out_auth);
#endif

#endif
