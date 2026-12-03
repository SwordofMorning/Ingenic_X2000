/*
 * uMTP Responder
 * Copyright (c) 2018 - 2020 Viveris Technologies
 *
 * uMTP Responder is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either
 * version 3.0 of the License, or (at your option) any later version.
 *
 * uMTP Responder is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License version 3 for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with uMTP Responder; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

/**
 * @file   mtp_op_sendobject.c
 * @brief  send object operation (hardened for >=4 GiB & ENOSPC error reporting).
 * @author Jean-Francois DEL NERO <Jean-Francois.DELNERO@viveris.fr>
 */

#include "buildconf.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>

#include "logs_out.h"

#include "mtp.h"
#include "mtp_helpers.h"
#include "mtp_constant.h"
#include "mtp_operations.h"

#include "usb_gadget_fct.h"

static uint32_t errno_to_mtp_response(int err)
{
	switch (err) {
	case ENOSPC:
	case EDQUOT:
		return MTP_RESPONSE_STORAGE_FULL;
	case EFBIG:
		return MTP_RESPONSE_OBJECT_TOO_LARGE;
	case EROFS:
		return MTP_RESPONSE_STORE_READ_ONLY;
	case EACCES:
	case EPERM:
		return MTP_RESPONSE_ACCESS_DENIED;
	default:
		return MTP_RESPONSE_GENERAL_ERROR;
	}
}

static int write_full_eintr(int fd, const unsigned char *buf, size_t len, int *err_out)
{
	size_t done = 0;

	while (done < len) {
		ssize_t nw = write(fd, buf + done, len - done);
		if (nw < 0) {
			if (errno == EINTR)
				continue;
			if (err_out)
				*err_out = errno;
			return -1;
		}
		if (nw == 0) {
			if (err_out)
				*err_out = EIO;
			return -1;
		}
		done += (size_t)nw;
	}
	return 0;
}

uint32_t mtp_op_SendObject(mtp_ctx * ctx,MTP_PACKET_HEADER * mtp_packet_hdr, int * size,uint32_t * ret_params, int * ret_params_size)
{
	uint32_t response_code;
	fs_entry * entry;
	unsigned char * tmp_ptr;
	char * full_path;
	int file;
	int sz;

	if(!ctx->fs_db)
		return MTP_RESPONSE_SESSION_NOT_OPEN;

	pthread_mutex_lock( &ctx->inotify_mutex );

	response_code = MTP_RESPONSE_GENERAL_ERROR;

	if( mtp_packet_hdr->code == MTP_OPERATION_SEND_PARTIAL_OBJECT && mtp_packet_hdr->operation == MTP_CONTAINER_TYPE_COMMAND )
	{
		ctx->SendObjInfoHandle = peek(mtp_packet_hdr, sizeof(MTP_PACKET_HEADER), 4);         // Get param 1 - Object handle
		ctx->SendObjInfoOffset = peek64(mtp_packet_hdr, sizeof(MTP_PACKET_HEADER) + 4, 8);   // Get param 2 - Offset in bytes
		ctx->SendObjInfoSize = peek(mtp_packet_hdr, sizeof(MTP_PACKET_HEADER) + 12, 4);      // Get param 3 - Max size in bytes
	}

	if( ctx->SendObjInfoHandle != 0xFFFFFFFF )
	{
		switch(mtp_packet_hdr->operation)
		{
			case MTP_CONTAINER_TYPE_DATA:
				entry = get_entry_by_handle(ctx->fs_db, ctx->SendObjInfoHandle);
				if(entry)
				{
					response_code = MTP_RESPONSE_GENERAL_ERROR;

					if( check_handle_access( ctx, entry, 0x00000000, 1, &response_code) )
					{
						pthread_mutex_unlock( &ctx->inotify_mutex );

						return response_code;
					}

					full_path = build_full_path(ctx->fs_db, mtp_get_storage_root(ctx, entry->storage_id), entry);
					if(full_path)
					{
						if( mtp_packet_hdr->code == MTP_OPERATION_SEND_PARTIAL_OBJECT )
							file = open(full_path,O_RDWR | O_LARGEFILE);
						else
							file = open(full_path,O_CREAT|O_WRONLY|O_TRUNC| O_LARGEFILE, S_IRUSR|S_IWUSR);

						if( file != -1 )
						{
							int write_err = 0;
							int read_err = 0;
							int saved_err = 0;
							int read_more = 0;

							ctx->transferring_file_data = 1;

							if (lseek64(file, ctx->SendObjInfoOffset, SEEK_SET) == (off64_t)-1)
							{
								write_err = 1;
								saved_err = errno;
							}

							sz = (*size >= (int)sizeof(MTP_PACKET_HEADER)) ?
								(*size - (int)sizeof(MTP_PACKET_HEADER)) : 0;
							tmp_ptr = ((unsigned char*)mtp_packet_hdr) + sizeof(MTP_PACKET_HEADER);

							if(sz > 0)
							{
								if( !write_err && write_full_eintr(file, tmp_ptr, (size_t)sz, &saved_err) != 0 )
								{
									write_err = 1;
									PRINT_ERROR("SendObject: write(%s, %d) failed: %s", full_path, sz, strerror(saved_err));
								}

								ctx->SendObjInfoSize = (ctx->SendObjInfoSize >= (mtp_size)sz) ?
									(ctx->SendObjInfoSize - (mtp_size)sz) : 0;
							}

							tmp_ptr = ctx->rdbuffer2;
							/*
							 * Enter streaming read_usb loop when:
							 *   1) First USB read filled the entire RX buffer (usb_rd_buffer_max_size), OR
							 *   2) Host sent a 12-byte header-only packet while container length > 12
							 *      (including 0xFFFFFFFF saturated >= 4 GiB - 12 B transfers), OR
							 *   3) SEND_PARTIAL_OBJECT still has remaining bytes to receive.
							 */
							if( *size == ctx->usb_rd_buffer_max_size )
								read_more = 1;
							else if( *size == (int)sizeof(MTP_PACKET_HEADER) &&
								 mtp_packet_hdr->length > (uint32_t)sizeof(MTP_PACKET_HEADER) )
								read_more = 1;
							else if( mtp_packet_hdr->code == MTP_OPERATION_SEND_PARTIAL_OBJECT &&
								 ctx->SendObjInfoSize > 0 )
								read_more = 1;

							while( read_more && !ctx->cancel_req )
							{
								sz = read_usb(ctx->usb_ctx, ctx->rdbuffer2, ctx->usb_rd_buffer_max_size);
								if( sz < 0 )
								{
									read_err = 1;
									PRINT_ERROR("SendObject: read_usb(%s) failed (%d)", full_path, sz);
									break;
								}

								if( sz > 0 )
								{
									if( !write_err && write_full_eintr(file, tmp_ptr, (size_t)sz, &saved_err) != 0 )
									{
										write_err = 1;
										PRINT_ERROR("SendObject: write(%s, %d) failed: %s", full_path, sz, strerror(saved_err));
									}

									ctx->SendObjInfoSize = (ctx->SendObjInfoSize >= (mtp_size)sz) ?
										(ctx->SendObjInfoSize - (mtp_size)sz) : 0;
								}

								read_more = (sz == ctx->usb_rd_buffer_max_size);
							}

							entry->size = lseek64(file, 0, SEEK_END);
							if( entry->size < 0 )
								entry->size = 0;

							ctx->transferring_file_data = 0;

							if( close(file) != 0 && !write_err )
							{
								write_err = 1;
								saved_err = errno;
							}

							if(ctx->cancel_req)
							{
								ctx->cancel_req = 0;
								if( mtp_packet_hdr->code != MTP_OPERATION_SEND_PARTIAL_OBJECT )
								{
									unlink(full_path);
									entry->flags |= ENTRY_IS_DELETED;
									ctx->SendObjInfoHandle = 0xFFFFFFFF;
								}

								free( full_path );

								pthread_mutex_unlock( &ctx->inotify_mutex );

								return MTP_RESPONSE_NO_RESPONSE;
							}

							if( write_err )
							{
								if( mtp_packet_hdr->code != MTP_OPERATION_SEND_PARTIAL_OBJECT )
								{
									unlink(full_path);
									entry->flags |= ENTRY_IS_DELETED;
									ctx->SendObjInfoHandle = 0xFFFFFFFF;
								}
								response_code = errno_to_mtp_response(saved_err);
							}
							else if( read_err )
							{
								if( mtp_packet_hdr->code != MTP_OPERATION_SEND_PARTIAL_OBJECT )
								{
									unlink(full_path);
									entry->flags |= ENTRY_IS_DELETED;
									ctx->SendObjInfoHandle = 0xFFFFFFFF;
								}
								response_code = MTP_RESPONSE_INCOMPLETE_TRANSFER;
							}
							else
							{
								if(ctx->usb_cfg.val_umask >= 0)
									chmod(full_path, 0777 & (~ctx->usb_cfg.val_umask));

								response_code = MTP_RESPONSE_OK;
							}
						}
						else
						{
							response_code = errno_to_mtp_response(errno);
						}

						free( full_path );
					}
				}
				else
				{
					response_code = MTP_RESPONSE_INVALID_OBJECT_HANDLE;
				}
			break;
			case MTP_CONTAINER_TYPE_COMMAND:
				PRINT_DEBUG("SEND_OBJECT : Handle 0x%.8x, Offset 0x%"SIZEHEX", Size 0x%"SIZEHEX,ctx->SendObjInfoHandle,ctx->SendObjInfoOffset,ctx->SendObjInfoSize);

				if( check_handle_access( ctx, NULL, ctx->SendObjInfoHandle, 1, &response_code) )
				{
					pthread_mutex_unlock( &ctx->inotify_mutex );

					return response_code;
				}

				// no response to send, wait for the data...
				response_code = MTP_RESPONSE_NO_RESPONSE;
			break;
			default:
			break;
		}
	}
	else
	{
		PRINT_WARN("MTP_OPERATION_SEND_OBJECT ! : Invalid Handle (0x%.8X)", ctx->SendObjInfoHandle);

		response_code = MTP_RESPONSE_INVALID_OBJECT_HANDLE;
	}

	pthread_mutex_unlock( &ctx->inotify_mutex );

	return response_code;
}
