/*
 * This file net.c is part of L1vm.
 *
 * (c) Copyright Stefan Pietzonke (info@midnight-coding.de), 2020
 *
 * L1vm is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * L1vm is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with L1vm.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "../../../include/global.h"
#include "../../../include/stack.h"

#if __linux__ || __HAIKU__
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <resolv.h>
#endif

#include "openssl/ssl.h"
#include "openssl/err.h"

// protos

extern S2 memory_bounds (S8 start, S8 offset_access);

/* set alignment for Android ARM */
#undef ALIGN
#if DO_ALIGNMENT
#define ALIGN		__attribute__ ((aligned(8)))
// #pragma message ("ALIGNMENT FOR 64 bit ON")
#else
#define ALIGN
#endif

#define SOCKADDRESSLEN      46      /* max ip len: IPv6 text is up to 45 chars + NUL */
#define SOCKBUFSIZE         10240    /* socket data buffer len */
#define SOCKTIMEO_SEC       60      /* I1: socket I/O timeout in seconds */

#define SOCKETOPEN 1              // state flags
#define SOCKETCLOSED 0

#define SOCKSERVER          0
#define SOCKCLIENT          1

#if _WIN32
#define SHUT_RDWR 2
#define MSG_NOSIGNAL MSG_WAITALL
#endif

typedef int NINT;

struct socket
{
    int socket;                              /* socket handle (fd fits in int, not S2) */
    int serv_conn;                          /* server connection (fd) */
    struct addrinfo *servinfo;
    U1 type;                                /* server / client */
    U1 state;                              /* open, closed */
    U1 ssl_conn;                                 /* 1 = SSL, 0 = normal */
    U1 client_ip[SOCKADDRESSLEN];           /* client ip */
    U1 buf[SOCKBUFSIZE];                   /* socket data buffer */

    // ssl stuff:
    SSL_CTX *ctx;
    SSL *ssl;
};

// was declared as static before:
struct socket *sockets = NULL;
S8 socketmax ALIGN = 0;

size_t strlen_safe (const char * str, S8  maxlen);

U1 get_sandbox_filename (U1 *filename, U1 *sandbox_filename, S2 max_name_len);

struct data_info data_info[MAXDATAINFO];
S8 data_info_ind;

S2 init_memory_bounds (struct data_info *data_info_orig, S8 data_info_ind_orig)
{
	if (data_info_orig == NULL || data_info_ind_orig < 0)
	{
		data_info_ind = -1;
		return (-1);
	}

	/* the VM loader uses data_info_ind as the index of the LAST valid
	   entry (valid entries are 0 .. data_info_ind), so clamp to
	   MAXDATAINFO - 1 and copy ind + 1 entries (N22) */
	if (data_info_ind_orig > MAXDATAINFO - 1)
	{
		data_info_ind_orig = MAXDATAINFO - 1;
	}

	memcpy (data_info, data_info_orig, ((size_t) data_info_ind_orig + 1) * sizeof (struct data_info));
	data_info_ind = data_info_ind_orig;

	return (0);
}

/* Like strlen_safe(), but returns maxlen when no NUL byte is found within
   maxlen bytes. strlen_safe() returns 0 in that case, which silently
   defeats "length too long" rejection checks (BUGREPORT I3/N4/N5/L9). */
S8 strlen_bounded (const U1 *str, S8 maxlen)
{
	S8 i ALIGN = 0;

	if (str == NULL || maxlen <= 0)
	{
		return (0);
	}

	while (i < maxlen)
	{
		if (str[i] == '\0')
		{
			return (i);
		}
		i++;
	}

	return (maxlen);	/* no NUL within maxlen bytes */
}

/* N2/N12: range-check a socket handle popped from the VM stack before any
   sockets[handle] access. Returns ERR_FILE_OK or an ERR_FILE_* code. */
S2 socket_range_check (S8 handle)
{
	if (sockets == NULL || socketmax <= 0)
	{
		return (ERR_FILE_OPEN);
	}

	if (handle < 0 || handle >= socketmax)
	{
		return (ERR_FILE_NUMBER);
	}

	return (ERR_FILE_OK);
}

/* N2: range + open-state check for functions that touch sockets[handle].buf
   before the I/O helpers run. Returns ERR_FILE_OK or an ERR_FILE_* code. */
S2 socket_open_check (S8 handle)
{
	S2 err ALIGN;

	err = socket_range_check (handle);
	if (err != ERR_FILE_OK)
	{
		return (err);
	}

	if (sockets[handle].state != SOCKETOPEN)
	{
		return (ERR_FILE_OPEN);
	}

	return (ERR_FILE_OK);
}

/* N17: check a program-supplied data address before dereferencing it.
   memory_bounds() tests start + offset_access <= end, where end is the
   index of the LAST valid byte, so offset 0 validates just the first
   byte of the variable the address belongs to. */
S2 data_addr_check (S8 addr, S8 last_offset)
{
#if BOUNDSCHECK
	if (memory_bounds (addr, last_offset) != 0)
	{
		return (ERR_FILE_NUMBER);
	}
#endif
	return (ERR_FILE_OK);
}

/* helper function (taken from bgnet_socket_programming) */
char *get_ip_str (const struct sockaddr *sa, char *s, size_t maxlen)
{
    switch (sa->sa_family)
    {
        case AF_INET:
            inet_ntop(AF_INET, &(((struct sockaddr_in *)sa)->sin_addr), s, maxlen);
            break;

        case AF_INET6:
            inet_ntop(AF_INET6, &(((struct sockaddr_in6 *)sa)->sin6_addr), s, maxlen);
            break;

        default:
            strncpy(s, "Unknown AF", maxlen);
            return NULL;
    }
    return s;
}


U1 *init_sockets (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 i ALIGN;
	S8 maxind ALIGN;

	sp = stpopi ((U1 *) &maxind, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("init_sockets: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// N12: validate requested number of socket slots
	if (maxind <= 0)
	{
		printf ("init_sockets: ERROR: invalid number of socket slots: %lli!\n", maxind);

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("init_sockets: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// N10: free an old array before re-allocating
	if (sockets != NULL)
	{
		free (sockets);
		sockets = NULL;
		socketmax = 0;
	}

	// allocate gobal mem structure
	sockets = (struct socket*) calloc (maxind, sizeof (struct socket));
	if (sockets == NULL)
	{
		printf ("init_sockets: ERROR can't allocate %lli memory indexes!\n", maxind);

		// N12: push a proper ERR_FILE_* code, not "1"
		sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("init_sockets: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	socketmax = maxind;	// save to global var

	// set all socket handles as CLOSED
    for (i = 0; i < socketmax; i++)
    {
        sockets[i].state = SOCKETCLOSED;
    }

    // error code ok
    // return-start
    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
	if (sp == NULL)
	{
		// error
		printf ("init_sockets: ERROR: stack corrupt!\n");
		return (NULL);
	}
	return (sp);
    // return-end
}

U1 *free_mem (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	if (sockets)
	{
		free (sockets);

		// N10: NULL the pointer, so range checks reject stale handles
		sockets = NULL;
		socketmax = 0;
	}
	return (sp);
}


S8 get_free_socket_handle (void)
{
	S8 i ALIGN;

	for (i = 0; i < socketmax; i++)
	{
		if (sockets[i].state == SOCKETCLOSED)
		{
			return (i);
		}
	}

	// no free file handle found
	return (-1);
}

U1 *open_server_socket (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle;
    U1 *hostname;
    S8 hostname_addr ALIGN;
    S8 hostname_len ALIGN;
    S8 port ALIGN;

    NINT yes = 1;
    int server, error;
    int status;
    U1 port_string[256];
    struct addrinfo hints;
    struct addrinfo *servinfo;
    // will point to the results
    memset (&hints, 0, sizeof hints); // make sure the struct is empty
    hints.ai_family = AF_UNSPEC;
    // don't care IPv4 or IPv6

    hints.ai_socktype = SOCK_STREAM; // TCP stream sockets

    handle = get_free_socket_handle ();
    if (handle == -1)
    {
        /* error socket list full */
        // N21: push handle placeholder + error code, like the other error paths
        sp = stpushi (-1, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}

        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: open_server_socket: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &port, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("open_server_socket: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &hostname_addr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("open_server_socket: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// N17: validate the program-supplied hostname address before use
	status = data_addr_check (hostname_addr, 0);
	if (status != ERR_FILE_OK)
	{
		printf ("ERROR: open_server_socket: hostname address %lli out of bounds!\n", hostname_addr);
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	hostname = &data[hostname_addr];

	// N17: reject overlong hostnames and check the whole string is inside
	// its declared variable (strlen_safe() returns 0 on overlong input - I3)
	hostname_len = strlen_bounded (hostname, MAXLINELEN);
	if (hostname_len >= MAXLINELEN - 1 || data_addr_check (hostname_addr, hostname_len) != ERR_FILE_OK)
	{
		printf ("ERROR: open_server_socket: hostname too long or out of bounds!\n");
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

    if (handle < 0 || handle >= socketmax)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        printf ("ERROR: open_server_socket: handle out of range!\n");
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    if (sockets[handle].state == SOCKETOPEN)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        printf ("ERROR: open_server_socket: handle %lli already open!\n", handle);
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    snprintf ((char *) port_string, 256, "%lld", port);
    // convert integer port number to a string

    // printf ("open_server_socket: hostname: %s, port: %s, port (num): %lld\n", hostname, port_string, port);

    if ((status = getaddrinfo ((const char *) hostname, (const char *) port_string, &hints, &servinfo)) != 0)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (status, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);    /* return error code */
    }

    server = socket (servinfo->ai_family, servinfo->ai_socktype, servinfo->ai_protocol);
    if (server == -1)
    {
        // N10: free the addrinfo list before returning
        freeaddrinfo (servinfo);

		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (errno, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    /* avoiding socket already in use error */

    error = (setsockopt (server, SOL_SOCKET, SO_REUSEADDR, (const char *) &yes, sizeof (NINT)));
    if (error == -1)
    {
        // N10: release socket and addrinfo list before returning
        close (server);
        freeaddrinfo (servinfo);

		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (errno, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    /* I1: I/O timeouts, so a stalled peer cannot hang the VM thread forever
       (accepted sockets inherit these options on Linux) */
    {
        struct timeval tv;
        tv.tv_sec = SOCKTIMEO_SEC;
        tv.tv_usec = 0;

        setsockopt (server, SOL_SOCKET, SO_RCVTIMEO, (const char *) &tv, sizeof (tv));
        setsockopt (server, SOL_SOCKET, SO_SNDTIMEO, (const char *) &tv, sizeof (tv));
    }

    error = bind (server, servinfo->ai_addr, servinfo->ai_addrlen);
    if (error == -1)
    {
        // N10: release socket and addrinfo list before returning
        close (server);
        freeaddrinfo (servinfo);

		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (errno, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    error = listen (server, SOMAXCONN);
    if (error == -1)
    {
        // N10: release socket and addrinfo list before returning
        close (server);
        freeaddrinfo (servinfo);

		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (errno, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // N11: clear the whole slot first, so no stale fields (ssl, ctx,
    // serv_conn, servinfo) survive from a previous use of this handle
    memset (&sockets[handle], 0, sizeof (struct socket));

    sockets[handle].socket = server;
    sockets[handle].serv_conn = 0;	// listening socket, no connection yet
    sockets[handle].servinfo = servinfo;
    sockets[handle].type = SOCKSERVER;
    sockets[handle].state = SOCKETOPEN;
    strcpy ((char *) sockets[handle].client_ip, "");
    sockets[handle].ssl_conn = 0;  // normal socket

    // return-start
    sp = stpushi (handle, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_server_socket: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_server_socket: ERROR: stack corrupt!\n");
        return (NULL);
    }
    // return-end

    return (sp);
}

U1 *open_accept_server (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle;
    int connection;
    struct sockaddr_storage client;
    socklen_t addr_size;
    S8 new_handle ALIGN;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: open_accept_server: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("open_server_socket: ERROR: stack corrupt!\n");
		return (NULL);
	}

    if (handle < 0 || handle >= socketmax)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

		printf ("ERROR: open_accept_server: handle out of range!\n");
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_accept_server: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    if (sockets[handle].state != SOCKETOPEN || sockets[handle].type != SOCKSERVER)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_accept_server: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    addr_size = sizeof client;
    connection = accept (sockets[handle].socket, (struct sockaddr *) &client, &addr_size);
    if (connection == -1)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (errno, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_accept_server: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    new_handle = get_free_socket_handle ();
    if (new_handle == -1)
    {
        // N10: close the accepted connection, it is dropped anyway
        close (connection);

		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        /* error socket list full */
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_accept_server: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // N11: clear the whole slot first, so no stale fields (ssl, ctx,
    // servinfo) survive from a previous use of this handle
    memset (&sockets[new_handle], 0, sizeof (struct socket));

    if (get_ip_str ((struct sockaddr *) &client, (char *) sockets[new_handle].client_ip, SOCKADDRESSLEN) == NULL)
    {
        // N10: close the accepted connection before returning
        close (connection);

		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_accept_server: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    sockets[new_handle].socket = connection;
    sockets[new_handle].serv_conn = connection;
    sockets[new_handle].servinfo = NULL;
    sockets[new_handle].state = SOCKETOPEN;
    sockets[new_handle].type = SOCKSERVER;
    sockets[new_handle].ssl_conn = 0;

    // return-start
    sp = stpushi (new_handle, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_accept_server: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_accept_server: ERROR: stack corrupt!\n");
        return (NULL);
    }
    // return-end

    return (sp);
}

U1 *open_client_socket (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    int client, error;
    int status;
    U1 port_string[256];
    U1 *hostname;
    S8 hostname_addr ALIGN;
    S8 hostname_len ALIGN;
    S8 handle;
    S8 port;

    struct addrinfo hints;
    struct addrinfo *servinfo;
    // will point to the results
    memset (&hints, 0, sizeof hints); // make sure the struct is empty
    hints.ai_family = AF_UNSPEC;
    // don't care IPv4 or IPv6

    hints.ai_socktype = SOCK_STREAM; // TCP stream sockets

    handle = get_free_socket_handle ();
    if (handle == -1)
    {
        /* error socket list full */
        // N21: push handle placeholder + error code, like the other error paths
        sp = stpushi (-1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: open_client_socket: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &port, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("open_client_socket: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &hostname_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("open_client_socket: ERROR: stack corrupt!\n");
        return (NULL);
    }

    // N17: validate the program-supplied hostname address before use
    status = data_addr_check (hostname_addr, 0);
    if (status != ERR_FILE_OK)
    {
        printf ("ERROR: open_client_socket: hostname address %lli out of bounds!\n", hostname_addr);
        sp = stpushi (-1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    hostname = &data[hostname_addr];

    // N17: reject overlong hostnames and check the whole string is inside
    // its declared variable (strlen_safe() returns 0 on overlong input - I3)
    hostname_len = strlen_bounded (hostname, MAXLINELEN);
    if (hostname_len >= MAXLINELEN - 1 || data_addr_check (hostname_addr, hostname_len) != ERR_FILE_OK)
    {
        printf ("ERROR: open_client_socket: hostname too long or out of bounds!\n");
        sp = stpushi (-1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    if (handle < 0 || handle >= socketmax)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        printf ("ERROR: open_client_socket: handle out of range!\n");
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    if (sockets[handle].state == SOCKETOPEN)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        printf ("ERROR: open_client_socket: handle %lli already open!\n", handle);
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    snprintf ((char *) port_string, 256, "%lld", port);
    // convert integer port number to a string

    if ((status = getaddrinfo ((const char *) hostname, (const char *) port_string, &hints, &servinfo)) != 0)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (status, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    client = socket (servinfo->ai_family, servinfo->ai_socktype, servinfo->ai_protocol);
    if (client == -1)
    {
        // N10: free the addrinfo list before returning
        freeaddrinfo (servinfo);

		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (errno, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    /* I1: I/O timeouts, so a stalled peer cannot hang the VM thread forever */
    {
        struct timeval tv;
        tv.tv_sec = SOCKTIMEO_SEC;
        tv.tv_usec = 0;

        setsockopt (client, SOL_SOCKET, SO_RCVTIMEO, (const char *) &tv, sizeof (tv));
        setsockopt (client, SOL_SOCKET, SO_SNDTIMEO, (const char *) &tv, sizeof (tv));
    }

    error = connect (client, servinfo->ai_addr, servinfo->ai_addrlen);
    if (error == -1)
    {
        // N10: release socket and addrinfo list before returning
        close (client);
        freeaddrinfo (servinfo);

		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket#: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (errno, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // N11: clear the whole slot first, so no stale fields (ssl, ctx)
    // survive from a previous use of this handle
    memset (&sockets[handle], 0, sizeof (struct socket));

    sockets[handle].socket = client;
    sockets[handle].serv_conn = 0;
    // N10: save servinfo in the slot, close_client_socket() frees it
    sockets[handle].servinfo = servinfo;
    sockets[handle].type = SOCKCLIENT;
    sockets[handle].state = SOCKETOPEN;
    sockets[handle].ssl_conn = 0;  // normal socket

    // return-start
    sp = stpushi (handle, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_client_socket: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_client_socket: ERROR: stack corrupt!\n");
        return (NULL);
    }
    // return-end

    return (sp);
}

U1 *close_server_socket (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle;
    int close_err ALIGN = 0;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: close_server_socket: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("close_server_socket: ERROR: stack corrupt!\n");
        return (NULL);
    }

    if (socket_range_check (handle) != ERR_FILE_OK)
    {
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    if (sockets[handle].state == SOCKETCLOSED || sockets[handle].type != SOCKSERVER)
    {
        sp = stpushi (ERR_FILE_CLOSE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // N10: shutdown failure must not abort - close() runs unconditionally
    shutdown (sockets[handle].socket, SHUT_RDWR);   /* 0x02*/

    if (close (sockets[handle].socket) == -1)
    {
        close_err = 1;
    }

    // N10: mark the slot CLOSED even if close() failed, and release all
    // resources attached to it
    sockets[handle].state = SOCKETCLOSED;
    sockets[handle].socket = 0;
    sockets[handle].serv_conn = 0;

    if (sockets[handle].ssl != NULL)
    {
        // an SSL server slot closed through the plain path: release it
        SSL_free (sockets[handle].ssl);
        sockets[handle].ssl = NULL;
    }

    if (sockets[handle].ctx != NULL)
    {
        SSL_CTX_free (sockets[handle].ctx);
        sockets[handle].ctx = NULL;
    }

    // servinfo now points to a linked list of 1 or more struct addrinfos
    // ... do everything until you don't need servinfo anymore ....
    if (sockets[handle].servinfo != NULL)
    {
        freeaddrinfo (sockets[handle].servinfo); // free the linked-list
        sockets[handle].servinfo = NULL;
    }

    if (close_err != 0)
    {
        sp = stpushi (ERR_FILE_CLOSE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_server_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // return-start
    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
	if (sp == NULL)
	{
		// error
		printf ("close_server_socket: ERROR: stack corrupt!\n");
		return (NULL);
	}
    return (sp);
    // return-end
}

U1 *close_accept_server (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle;
    int close_err ALIGN = 0;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: close_accept_server: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("close_accept_server: ERROR: stack corrupt!\n");
        return (NULL);
    }

    if (socket_range_check (handle) != ERR_FILE_OK)
    {
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_accept_server: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    if (sockets[handle].state == SOCKETCLOSED || sockets[handle].type != SOCKSERVER)
    {
        sp = stpushi (ERR_FILE_CLOSE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_accept_server: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // N10: shutdown failure must not abort - close() runs unconditionally
    shutdown (sockets[handle].serv_conn, SHUT_RDWR);

    if (close (sockets[handle].serv_conn) == -1)
    {
        close_err = 1;
    }

    // N10: mark the slot CLOSED even if close() failed, and release all
    // resources attached to it
    strcpy ((char *) sockets[handle].client_ip, "");

    sockets[handle].state = SOCKETCLOSED;
    sockets[handle].socket = 0;
    sockets[handle].serv_conn = 0;

    if (sockets[handle].ssl != NULL)
    {
        // an accepted SSL slot closed through the plain path: release it
        SSL_free (sockets[handle].ssl);
        sockets[handle].ssl = NULL;
    }

    if (sockets[handle].servinfo != NULL)
    {
        freeaddrinfo (sockets[handle].servinfo);
        sockets[handle].servinfo = NULL;
    }

    if (close_err != 0)
    {
        sp = stpushi (ERR_FILE_CLOSE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_accept_server: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // return-start
    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
	if (sp == NULL)
	{
		// error
		printf ("close_accept_server: ERROR: stack corrupt!\n");
		return (NULL);
	}
    return (sp);
    // return-end
}

U1 *close_client_socket (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle;
    int close_err ALIGN = 0;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: close_client_socket: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("close_client_socket: ERROR: stack corrupt!\n");
        return (NULL);
    }

    if (socket_range_check (handle) != ERR_FILE_OK)
    {
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_client_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    if (sockets[handle].state == SOCKETCLOSED || sockets[handle].type != SOCKCLIENT)
    {
        sp = stpushi (ERR_FILE_CLOSE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_client_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // N10: shutdown failure must not abort - close() runs unconditionally
    shutdown (sockets[handle].socket, SHUT_RDWR);

    if (close (sockets[handle].socket) == -1)
    {
        close_err = 1;
    }

    // N10: mark the slot CLOSED even if close() failed, and release all
    // resources attached to it
    sockets[handle].state = SOCKETCLOSED;
    sockets[handle].socket = 0;
    sockets[handle].serv_conn = 0;

    if (sockets[handle].ssl != NULL)
    {
        // an SSL client slot closed through the plain path: release it
        SSL_free (sockets[handle].ssl);
        sockets[handle].ssl = NULL;
    }

    if (sockets[handle].ctx != NULL)
    {
        SSL_CTX_free (sockets[handle].ctx);
        sockets[handle].ctx = NULL;
    }

    // N10: free the addrinfo list saved by open_client_socket()
    if (sockets[handle].servinfo != NULL)
    {
        freeaddrinfo (sockets[handle].servinfo);
        sockets[handle].servinfo = NULL;
    }

    if (close_err != 0)
    {
        sp = stpushi (ERR_FILE_CLOSE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_client_socket: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // return-start
    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
	if (sp == NULL)
	{
		// error
		printf ("close_client_socket: ERROR: stack corrupt!\n");
		return (NULL);
	}
    return (sp);
    // return-end
}

U1 *get_clientaddr (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle;
    S8 client_len ALIGN;
    S8 ret_addr ALIGN;
    S8 i ALIGN;
    U1 *ret_data = data;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: getclientaddr: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &ret_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("getclientaddr: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("getclientaddr: ERROR: stack corrupt!\n");
        return (NULL);
    }

    if (handle < 0 || handle > socketmax - 1)
    {
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("getclientaddr: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    if (sockets[handle].state == SOCKETCLOSED || sockets[handle].type != SOCKSERVER)
    {
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("getclientaddr: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // N7: scan only within the client_ip buffer and copy exactly
    // strlen+1 bytes (string + NUL), bounds-checked against the target
    client_len = strlen_safe ((const char *) sockets[handle].client_ip, SOCKADDRESSLEN) + 1;

    if (data_addr_check (ret_addr, client_len) != ERR_FILE_OK)
    {
        printf ("ERROR: get_clientaddr: return address %lli out of bounds!\n", ret_addr);
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("getclientaddr: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    for (i = 0; i < client_len; i++)
    {
        ret_data[ret_addr + i] = sockets[handle].client_ip[i];
    }

    // return-start
    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("getclientaddr: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

U1 *get_hostname (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    U1 hostname[256];
    S2 hostname_len;
    S8 ret_addr ALIGN;
    S8 i ALIGN;
    U1 *ret_data = data;

    sp = stpopi ((U1 *) &ret_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("get_hostname: ERROR: stack corrupt!\n");
        return (NULL);
    }

    // N23: gethostname() may leave the buffer unterminated on truncation
    if (gethostname ((char *) hostname, sizeof (hostname)) == -1)
    {
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("get_hostname: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    hostname[sizeof (hostname) - 1] = '\0';

    hostname_len = strlen_safe ((char *) hostname, sizeof (hostname)) + 1;

    // N16: check covers hostname_len bytes, so the copy loop below must
    // write exactly hostname_len bytes (string + NUL), not hostname_len + 1
    #if BOUNDSCHECK
    if (memory_bounds (ret_addr, hostname_len - 1) != 0)
    {
        printf ("get_hostname: string oveflow!\n");
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("get_hostname: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }
    #endif

    for (i = 0; i < hostname_len; i++)
    {
        ret_data[ret_addr + i] = hostname[i];
    }

    // return-start
    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("get_hostname: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

U1 *get_hostbyname (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    U1 *hostname;
    S8 hostname_addr ALIGN;
    S8 hostname_len ALIGN;
    S8 ret_addr ALIGN;
    U1 ret[256];
    U1 ipstr[64];
    S2 ret_len;
    S8 i ALIGN;
    U1 *ret_data = data;

    struct hostent *hp = NULL;
    struct in_addr addr;

    sp = stpopi ((U1 *) &ret_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("getclientaddr: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &hostname_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("getclientaddr: ERROR: stack corrupt!\n");
        return (NULL);
    }

    // N17: validate the program-supplied hostname address before use
    if (data_addr_check (hostname_addr, 0) != ERR_FILE_OK)
    {
        printf ("ERROR: get_hostbyname: hostname address %lli out of bounds!\n", hostname_addr);
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyname: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    hostname = &data[hostname_addr];

    // N17: reject overlong hostnames and check the whole string is inside
    // its declared variable
    hostname_len = strlen_bounded (hostname, MAXLINELEN);
    if (hostname_len >= MAXLINELEN - 1 || data_addr_check (hostname_addr, hostname_len) != ERR_FILE_OK)
    {
        printf ("ERROR: get_hostbyname: hostname too long or out of bounds!\n");
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyname: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    hp = (struct hostent *) gethostbyname ((const char *) hostname);
    if (hp == NULL)
    {
        // N15: lookup failure must NOT report ERR_FILE_OK
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyname: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    if (hp->h_addr_list[0] != NULL)
    {
        memcpy (&addr, hp->h_addr_list[0], sizeof (struct in_addr));

        // N15: use inet_ntop() with an explicit buffer; the old
        // strlen_safe (inet_ntoa (addr), MAXLINELEN) <= 256 check was dead
        // code (strlen_safe never returns more than maxlen - 1)
        if (inet_ntop (AF_INET, &addr, (char *) ipstr, sizeof (ipstr)) == NULL)
        {
            sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
            if (sp == NULL)
            {
                // error
                printf ("get_hostbyname: ERROR: stack corrupt!\n");
                return (NULL);
            }
            return (sp);
        }

        strcpy ((char *) ret, (char *) ipstr);

        ret_len = strlen_safe ((char *) ret, MAXLINELEN) + 1;

        // N16: check covers ret_len bytes, copy exactly ret_len bytes
        #if BOUNDSCHECK
        if (memory_bounds (ret_addr, ret_len - 1) != 0)
        {
            printf ("get_hostbyname: string oveflow!\n");
            sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
            if (sp == NULL)
            {
                // error
                printf ("get_hostbyname: ERROR: stack corrupt!\n");
                return (NULL);
            }
            return (sp);
        }
        #endif

        for (i = 0; i < ret_len; i++)
        {
            ret_data[ret_addr + i] = ret[i];
        }

        // return-start
        sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyname: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
        // return-end
    }
    else
    {
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyname: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }
}

U1 *get_hostbyaddr (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    U1 *addr;
    S8 addr_addr ALIGN;
    S8 addr_len ALIGN;
    U1 hostname[256];
    S2 hostname_len;
    S8 ret_addr ALIGN;
    S8 i ALIGN;
    U1 *ret_data = data;

    struct hostent *hp;
    struct in_addr hostaddr;

    sp = stpopi ((U1 *) &ret_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("getclientaddr: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &addr_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("getclientaddr: ERROR: stack corrupt!\n");
        return (NULL);
    }

    // N17: validate the program-supplied address string before use
    if (data_addr_check (addr_addr, 0) != ERR_FILE_OK)
    {
        printf ("ERROR: get_hostbyaddr: address %lli out of bounds!\n", addr_addr);
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyaddr: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    addr = &data[addr_addr];

    // N17: reject overlong address strings and check the whole string is
    // inside its declared variable
    addr_len = strlen_bounded (addr, MAXLINELEN);
    if (addr_len >= MAXLINELEN - 1 || data_addr_check (addr_addr, addr_len) != ERR_FILE_OK)
    {
        printf ("ERROR: get_hostbyaddr: address too long or out of bounds!\n");
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyaddr: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    // N24: inet_addr() returns INADDR_NONE on invalid input
    hostaddr.s_addr = inet_addr ((const char *) addr);
    if (hostaddr.s_addr == INADDR_NONE)
    {
        printf ("ERROR: get_hostbyaddr: invalid address string!\n");
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyaddr: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    hp = (struct hostent *) gethostbyaddr ((const char *) &hostaddr, sizeof (struct in_addr), AF_INET);
    if (hp == NULL)
    {
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyaddr: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    // the old strlen_safe () <= 255 check was defeated by overlong input
    // (strlen_safe returns 0 then); use a bounded scan and copy bounded
    if (strlen_bounded ((const U1 *) hp->h_name, sizeof (hostname)) >= sizeof (hostname))
    {
        printf ("ERROR: get_hostbyaddr: resolved hostname too long!\n");
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyaddr: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    strcpy ((char *) hostname, hp->h_name);

    hostname_len = strlen_safe ((const char *) hostname, sizeof (hostname)) + 1;

    // N16: check covers hostname_len bytes, copy exactly hostname_len bytes
    #if BOUNDSCHECK
    if (memory_bounds (ret_addr, hostname_len - 1) != 0)
    {
        printf ("get_hostbyaddr: string oveflow!\n");
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("get_hostbyaddr: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }
    #endif

    for (i = 0; i < hostname_len; i++)
    {
        ret_data[ret_addr + i] = hostname[i];
    }

    // return-start
    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("get_hostbyaddr: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

// helper functions endianess

#if ! MACHINE_BIG_ENDIAN
S8 htonq (S8 num)
{
    U1 *num_ptr, *new_ptr;
    S8 newv ALIGN;

    num_ptr = (U1 *) &num;
    new_ptr = (U1 *) &newv;

    new_ptr[0] = num_ptr[7];
    new_ptr[1] = num_ptr[6];
    new_ptr[2] = num_ptr[5];
    new_ptr[3] = num_ptr[4];
    new_ptr[4] = num_ptr[3];
    new_ptr[5] = num_ptr[2];
    new_ptr[6] = num_ptr[1];
    new_ptr[7] = num_ptr[0];

    return (newv);
}

S8 ntohq (S8 num)
{
    U1 *num_ptr, *new_ptr;
    S8 newv ALIGN;

    num_ptr = (U1 *) &num;
    new_ptr = (U1 *) &newv;

    new_ptr[0] = num_ptr[7];
    new_ptr[1] = num_ptr[6];
    new_ptr[2] = num_ptr[5];
    new_ptr[3] = num_ptr[4];
    new_ptr[4] = num_ptr[3];
    new_ptr[5] = num_ptr[2];
    new_ptr[6] = num_ptr[1];
    new_ptr[7] = num_ptr[0];

    return (newv);
}

#else
S8 htonq (S8 num)
{
	return (num);
}

S8 ntohq (S8 num)
{
	return (num);
}
#endif

F8 htond (F8 hostd)
{
    U1 *netdptr;
    U1 *hostdptr;
    S2 i;
    F8 netd ALIGN = 0;

    netdptr = (U1 *) &netd;

    hostdptr = (U1 *) &hostd;
    hostdptr += sizeof (F8) - 1;

    #if ! MACHINE_BIG_ENDIAN
        for (i = 0; i <= sizeof (F8) - 1; i++)
        {
            *netdptr++ = *hostdptr--;
        }
    #else
        netd = hostd;
    #endif

    return (netd);
}

F8 ntohd (F8 netd)
{
    U1 *netdptr;
    U1 *hostdptr;
    S2 i;
    F8 hostd ALIGN = 0;

    hostdptr = (U1 *) &hostd;

    netdptr = (U1 *) &netd;
    netdptr += sizeof (F8) - 1;

    #if ! MACHINE_BIG_ENDIAN
        for (i = 0; i <= sizeof (F8) - 1; i++)
        {
            *hostdptr++ = *netdptr--;
        }
    #else
        hostd = netd;
    #endif

    return (hostd);
}


// socket read/write functions

U1 exe_sread (S8 slist_ind, S8 len)
{
    U1 *buf;
    int sockh = 0;
    int ret ALIGN;
    S8 todo, buf_ind = 0;

    if (sockets == NULL || slist_ind < 0 || slist_ind > socketmax - 1)
    {
        return (ERR_FILE_NUMBER);
    }

    if (sockets[slist_ind].state != SOCKETOPEN)
    {
        return (ERR_FILE_OPEN);
    }

    if (len < 0 || len > SOCKBUFSIZE)
    {
        return (ERR_FILE_READ);
    }

    switch (sockets[slist_ind].type)
    {
        case SOCKSERVER:
            // N13: a listening server slot has no accepted connection yet;
            // reading through it would hit fd 0 (stdin)
            if (sockets[slist_ind].serv_conn == 0)
            {
                return (ERR_FILE_OPEN);
            }
            sockh = sockets[slist_ind].serv_conn;
            break;

        case SOCKCLIENT:
            sockh = sockets[slist_ind].socket;
            break;
    }

    todo = len;
    buf = sockets[slist_ind].buf;

    while (todo > 0)
    {
        if (sockets[slist_ind].ssl_conn == 0)
        {
            ret = recv (sockh, (char *) &(buf[buf_ind]), todo, MSG_NOSIGNAL);
            if (ret == 0)
            {
                // N1: peer closed the connection - report EOF, do not loop
                return (ERR_FILE_EOF);
            }
            if (ret < 0)
            {
                return (errno);
            }
        }
        else
        {
            // SSL read
            ret = SSL_read (sockets[slist_ind].ssl, (char *) &(buf[buf_ind]), todo);
            if (ret <= 0)
            {
                // N1: classify the SSL error instead of looping/reading errno
                int ssl_err ALIGN = SSL_get_error (sockets[slist_ind].ssl, ret);

                if (ssl_err == SSL_ERROR_ZERO_RETURN)
                {
                    return (ERR_FILE_EOF);
                }
                return (ERR_FILE_READ);
            }
        }

        todo = todo - ret;
        buf_ind = buf_ind + ret;
    }

    return (ERR_FILE_OK);
}

U1 exe_swrite (S8 slist_ind, S8 len)
{
    U1 *buf;
    int sockh = 0;
    int ret ALIGN;
    S8 todo, buf_ind = 0;

    if (sockets == NULL || slist_ind < 0 || slist_ind > socketmax - 1)
    {
        return (ERR_FILE_NUMBER);
    }

    if (sockets[slist_ind].state != SOCKETOPEN)
    {
        return (ERR_FILE_OPEN);
    }

    if (len < 0 || len > SOCKBUFSIZE)
    {
        return (ERR_FILE_WRITE);
    }

    switch (sockets[slist_ind].type)
    {
        case SOCKSERVER:
            // N13: a listening server slot has no accepted connection yet;
            // writing through it would hit fd 0 (stdout)
            if (sockets[slist_ind].serv_conn == 0)
            {
                return (ERR_FILE_OPEN);
            }
            sockh = sockets[slist_ind].serv_conn;
            break;

        case SOCKCLIENT:
            sockh = sockets[slist_ind].socket;
            break;
    }

    todo = len;
    buf = sockets[slist_ind].buf;

    while (todo > 0)
    {
        if (sockets[slist_ind].ssl_conn == 0)
        {
            ret = send (sockh, (const char *) &(buf[buf_ind]), todo, MSG_NOSIGNAL);
            if (ret < 0)
            {
                return (errno);
            }
            if (ret == 0)
            {
                // nothing sent: avoid an endless loop
                return (ERR_FILE_WRITE);
            }
        }
        else
        {
            // SSL write
            ret = SSL_write (sockets[slist_ind].ssl, (const char *) &(buf[buf_ind]), todo);
            if (ret <= 0)
            {
                // N1: classify the SSL error instead of looping/reading errno
                int ssl_err ALIGN = SSL_get_error (sockets[slist_ind].ssl, ret);

                if (ssl_err == SSL_ERROR_ZERO_RETURN)
                {
                    return (ERR_FILE_EOF);
                }
                return (ERR_FILE_WRITE);
            }
        }

        todo = todo - ret;
        buf_ind = buf_ind + ret;
    }

    return (ERR_FILE_OK);
}

/* read ------------------------------------------------------------- */

U1 *socket_read_byte (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    U1 ret;
    S8 handle;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_read_byte: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_byte: ERROR: stack corrupt!\n");
        return (NULL);
    }

    ret = exe_sread (handle, sizeof (U1));
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_read_byte: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_read_byte: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // printf ("socket_read_byte: '%c'\n", sockets[handle].buf[0]);

    // return-start
    sp = stpushi (sockets[handle].buf[0], sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_byte: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_byte: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

U1 *socket_read_byte_array (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 read_byte_array_addr ALIGN;
    U1 ret;
    S8 handle;
    S8 len ALIGN;
    S8 i ALIGN;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!
        printf ("FATAL ERROR: socket_read_byte_array: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &len, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_byte_array: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &read_byte_array_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_byte_array: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_byte_array: ERROR: stack corrupt!\n");
        return (NULL);
    }

    if (len >= SOCKBUFSIZE)
    {
        printf ("socket_read_byte_array: ERROR: read data greater as buffer %i!\n", SOCKBUFSIZE);
        // N21: push an error code instead of returning NULL
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_read_byte_array: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // check if len is in legal range
    #if BOUNDSCHECK
    if (memory_bounds (read_byte_array_addr, len - 1) != 0)
    {
        printf ("socket_read_byte_array: ERROR: read array buffer oveflow!\n");
        // N21: push an error code instead of returning NULL
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_read_byte_array: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }
    #endif

    ret = exe_sread (handle, len);
    if (ret != ERR_FILE_OK) {
         sp = stpushi (ret, sp, sp_bottom);
         if (sp == NULL)
         {
             // error
             printf ("socket_read_byte_array: ERROR: stack corrupt!\n");
             return (NULL);
         }
         return (sp);
    }

    // copy data to variable
    for (i = 0; i < len; i++)
    {
        data[read_byte_array_addr + i] = sockets[handle].buf[i];
    }

    sp = stpushi (ret, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_byte_array: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
}


U1 *socket_read_int64 (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
    S8 handle;
    S8 n ALIGN = 0;
    U1 *ptr;
    S8 value ALIGN;
    S8 i ALIGN;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_read_int64: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

    ret = exe_sread (handle, sizeof (S8));
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_read_int64: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_read_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    ptr = (U1 *) &n;

    for (i = 0; i <= sizeof (S8) - 1; i++)
    {
        *ptr++ = sockets[handle].buf[i];
    }

    value = ntohq (n);

    // return-start
    sp = stpushi (value, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

// EDIT

U1 *socket_read_double (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
    S8 handle;
    F8 n ALIGN = 0;
    U1 *ptr;
    F8 value ALIGN;
    S8 i ALIGN;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_read_double: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

    ret = exe_sread (handle, sizeof (F8));
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushd (0.0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_read_double: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_read_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    ptr = (U1 *) &n;

    for (i = 0; i <= sizeof (F8) - 1; i++)
    {
        *ptr++ = sockets[handle].buf[i];
    }

    value = ntohd (n);

    // return-start
    sp = stpushd (value, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_double: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

U1 *socket_read_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
     /* read CRLF or LF terminated line */

    S8 ret ALIGN;
    S8 ret_addr ALIGN;
    S8 handle;
    U1 ch = '\0';
    S8 slen ALIGN;
    U1 end = FALSE;
    U1 error = FALSE;
    S8 i ALIGN = 0;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_read_string: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &slen, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &ret_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_read_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

    // check if len is in legal range
    // N16: the loop below writes content to indices 0 .. slen - 1 and the
    // NUL to index <= slen, so slen + 1 bytes must be inside the variable
    #if BOUNDSCHECK
    if (memory_bounds (ret_addr, slen) != 0)
    {
        printf ("socket_read_string: ERROR: read array buffer oveflow!\n");
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_read_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }
    #endif

    while (! end)
    {
        ret = exe_sread (handle, sizeof (U1));
        if (ret != ERR_FILE_OK)
        {
            error = TRUE;

			break;
        }

        ch = sockets[handle].buf[0];

        if (ch != '\n')
        {
            if (i < slen)
            {
                data[ret_addr + i] = ch;
                i++;
            }
            else
            {
               error = TRUE; end = TRUE;
            }
        }
        else
        {
            /* line end */
            data[ret_addr + i] = '\0';
            end = TRUE;
        }
    }

    if (error == FALSE)
    {
        // return-start
        sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_read_string: ERROR: stack corrupt!\n");
            return (NULL);
        }
        // return-end
    }
    else
    {
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_read_string: ERROR: stack corrupt!\n");
            return (NULL);
        }
    }
    return (sp);
}


// write ------------------------------------------------------------

U1 *socket_write_byte (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 send_byte ALIGN;
    U1 ret;
    S8 handle;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_write_byte: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &send_byte, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_byte: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_byte: ERROR: stack corrupt!\n");
        return (NULL);
    }

    // N2: validate the handle before writing into sockets[handle].buf
    ret = socket_open_check (handle);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_write_byte: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    sockets[handle].buf[0] = (U1) send_byte;

    ret = exe_swrite (handle, sizeof (U1));
    sp = stpushi (ret, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_byte: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
}

U1 *socket_write_byte_array (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 write_byte_array_addr ALIGN;
    U1 ret;
    S8 handle;
    S8 len ALIGN;
    S8 i ALIGN;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!
        printf ("FATAL ERROR: socket_write_byte_array: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &len, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_byte_array: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &write_byte_array_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_byte_array: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_byte_array: ERROR: stack corrupt!\n");
        return (NULL);
    }

    if (len >= SOCKBUFSIZE)
    {
        printf ("socket_write_byte_array: ERROR: send data greater as buffer %i!\n", SOCKBUFSIZE);
        // N21: push an error code instead of returning NULL
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_write_byte_array: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // check if len is in legal range
    #if BOUNDSCHECK
    if (memory_bounds (write_byte_array_addr, len - 1) != 0)
    {
        printf ("socket_write_byte_array: ERROR: send array buffer oveflow!\n");
        // N21: push an error code instead of returning NULL
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_write_byte_array: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }
    #endif

    // N2: validate the handle before writing into sockets[handle].buf
    ret = socket_open_check (handle);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_write_byte_array: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    for (i = 0; i < len; i++)
    {
        sockets[handle].buf[i] = (U1) data[write_byte_array_addr + i];
    }

    ret = exe_swrite (handle, len);
    sp = stpushi (ret, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_byte_array: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
}

U1 *socket_write_int64 (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
    S8 handle;
    U1 *ptr;
    S8 n ALIGN;
    S8 send_int64 ALIGN;
    S8 i ALIGN;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_write_int64: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &send_int64, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

    // N2: validate the handle before writing into sockets[handle].buf
    ret = socket_open_check (handle);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_write_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    n = htonq (send_int64);
    ptr = (U1 *) &n;

    for (i = 0; i <= sizeof (S8) - 1; i++)
    {
        sockets[handle].buf[i] = *ptr++;
    }

    // ret = exe_swrite (handle, sizeof (U1)); ERROR???
	ret = exe_swrite (handle, sizeof (S8));
    sp = stpushi (ret, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
}

U1 *socket_write_double (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
    S8 handle;
    U1 *ptr;
    F8 n ALIGN;
    F8 send_double ALIGN;
    S8 i ALIGN;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_write_double: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &send_double, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

    // N2: validate the handle before writing into sockets[handle].buf
    ret = socket_open_check (handle);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_write_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    n = htond (send_double);
    ptr = (U1 *) &n;

    for (i = 0; i <= sizeof (S8) - 1; i++)
    {
        sockets[handle].buf[i] = *ptr++;
    }

    // N14: send the whole 8-byte double, not a single byte
    ret = exe_swrite (handle, sizeof (F8));
    sp = stpushi (ret, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_double: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
}

U1 *socket_write_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
     /* write string + LF terminated line */

    S8 ret ALIGN;
    S8 send_addr ALIGN;
    S8 send_len ALIGN;
    S8 handle;
    S8 i ALIGN;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_write_string: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &send_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_write_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

    // N17: validate the program-supplied string address before use
    ret = data_addr_check (send_addr, 0);
    if (ret != ERR_FILE_OK)
    {
        printf ("ERROR: socket_write_string: string address %lli out of bounds!\n", send_addr);
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_write_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // N3/N17: bounded scan - strlen_bounded() returns SOCKBUFSIZE - 1 when
    // the string is not NUL-terminated within the socket buffer, and the
    // whole string must fit inside its declared variable
    send_len = strlen_bounded (&data[send_addr], SOCKBUFSIZE - 1);
    if (send_len >= SOCKBUFSIZE - 1 || data_addr_check (send_addr, send_len) != ERR_FILE_OK)
    {
        // N3: reject the string instead of copying past the buffer
        printf ("ERROR: socket_write_string: string too long or out of bounds!\n");
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_write_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // N2: validate the handle before writing into sockets[handle].buf
    ret = socket_open_check (handle);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_write_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // copy string + NUL, bounded by the validated length
    for (i = 0; i <= send_len; i++)
    {
        sockets[handle].buf[i] = data[send_addr + i];
    }

    // the line protocol terminates lines with '\n' (I2: kept as-is)
    sockets[handle].buf[send_len] = '\n';

	ret = exe_swrite (handle, send_len + 1);
	sp = stpushi (ret, sp, sp_bottom);
	if (sp == NULL)
	{
		// error
		printf ("socket_write_string: ERROR: stack corrupt!\n");
		return (NULL);
	}
    return (sp);
}

// get mimetype from file suffix: .* ==========================================

U1 *get_mimetype_from_filename (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	U1 endingstr[256];
	U1 dotch = '.';
	S8 slen ALIGN;
	S8 mime_len ALIGN;
	S8 i ALIGN;
	S8 j ALIGN;
	S8 dotpos ALIGN;
	S8 filename_addr ALIGN;
	S8 mimetype_addr ALIGN;
	S8 mimetype_len ALIGN;

	// N25: the table has 37 entries but the old hardcoded bound of 31
	// (loop i <= mimetypes) never checked L1COM .. L1DBG
	S8 mimetypes ALIGN;		// last valid index, set from the table size
	S8 found_mimetype ALIGN = 0;

	U1 mimetype_octet_stream[] = "application/octet-stream";

	struct mimetype
	{
		U1 ending[256];
		U1 mimetype[256];
	};

	struct mimetype mimetype[] =
	{
 		{ "HTML", "text/html" },
		{ "HTM", "text/html" },
		{ "TXT", "text/plain" },
		{ "DOC", "text/plain" },
		{ "GUIDE", "text/aguide" },
		{ "GIF", "image/gif" },
		{ "BMP", "image/bmp" },
		{ "PNG", "image/png" },
		{ "JPEG", "image/jpeg" },
		{ "JPG", "image/jpeg" },
		{ "WAV", "audio/*"},
		{ "AU", "audio/*" },
		{ "8SVX", "audio/*" },
		{ "MP3", "audio/*" },
		{ "MIDI", "audio/*" },
		{ "MID", "audio/*" },
		{ "ZIP", "application/octet-stream" },
		{ "BZ2", "application/octet-stream" },
		{ "GZ", "application/octet-stream" },
		{ "LHA", "application/octet-stream" },
		{ "LZH", "application/octet-stream" },
		{ "LZX", "application/octet-stream" },
		{ "TAR", "application/octet-stream" },
		{ "EXE", "application/octet-stream" },
		{ "APK", "application/octet-stream" },
		{ "PS", "application/postscript" },
		{ "PDF", "application/pdf" },
		{ "MOV", "application/quicktime" },
		{ "MOOV", "application/quicktime" },
		{ "MP4", "video/mp4" },
		{ "AVI", "video/avi" },
		{ "ISO", "application/octet-stream" },
        { "L1COM", "text/plain" }, 
        { "L1H", "text/plain" },
        { "L1ASM", "text/plain" },
        { "L1OBJ", "application/octet-stream" },
        { "L1DBG", "text/plain" }
	};

	// N25: the table has more entries than the old hardcoded bound of 31
	// (loop i <= mimetypes) ever checked, so L1COM .. L1DBG never matched
	mimetypes = (S8) (sizeof (mimetype) / sizeof (mimetype[0])) - 1; // last valid index

	sp = stpopi ((U1 *) &mimetype_len, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &mimetype_addr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &filename_addr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
		return (NULL);
	}


	// N17: validate the program-supplied addresses before reading/writing
	if (data_addr_check (filename_addr, 0) != ERR_FILE_OK ||
	    data_addr_check (mimetype_addr, 0) != ERR_FILE_OK)
	{
		printf ("get_mimetype_from_filename: ERROR: address out of bounds!\n");

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// get .* part of filename

	dotpos = -1;
	// N5: strlen_safe() returns 0 for overlong input, which silently
	// defeated the length checks; use a bounded scan instead
	slen = strlen_bounded (&data[filename_addr], MAXLINELEN);
	if (slen >= MAXLINELEN - 1 || data_addr_check (filename_addr, slen) != ERR_FILE_OK)
	{
		printf ("get_mimetype_from_filename: ERROR: filename too long or out of bounds!\n");

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	for (i = slen - 1; i >= 0; i--)
	{
		if (data[filename_addr + i] == dotch)
		{
			dotpos = i;
			break;
		}
	}

	if (dotpos == -1)
	{
		// no file ending: .* found
		// N16/N5: the destination must hold "application/octet-stream"
		if (mimetype_len < 25 || data_addr_check (mimetype_addr, 24) != ERR_FILE_OK)
		{
			printf ("get_mimetype_from_filename: ERROR mimetype string overflow!\n");

			sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
				return (NULL);
			}
			return (sp);
		}

		strcpy ((char *) &data[mimetype_addr], "application/octet-stream");
		sp = stpushi (0, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// N5: bound the copy by the size of endingstr[] - the old loop could
	// run past the end for filenames with an overlong ending
	if (slen - dotpos - 1 >= (S8) sizeof (endingstr))
	{
		printf ("get_mimetype_from_filename: ERROR: file ending too long!\n");

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	j = 0;
	for (i = dotpos + 1; i < slen; i++)
	{
		endingstr[j] = toupper (data[filename_addr + i]);
		j++;
	}
	endingstr[j] = '\0';	// set end of string

	// printf ("get_mimetype_from_filename: ending: '%s'\n", endingstr);

	// get mimetype from file ending: -----------------------------------------

	for (i = 0; i <= mimetypes; i++)
	{
		if (strcmp ((const char *) endingstr, (const char *) mimetype[i].ending) == 0)
		{
			// found mimetype
			mime_len = strlen_safe ((const char *) mimetype[i].mimetype, MAXLINELEN);
			if (mime_len > mimetype_len - 1)
			{
				printf ("get_mimetype_from_filename: ERROR mimetype string overflow!\n");

				sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
				if (sp == NULL)
				{
					// error
					printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
					return (NULL);
				}
				return (sp);		// exit
			}
			else
			{
				// N16: validate the destination before the copy
				if (data_addr_check (mimetype_addr, mime_len) != ERR_FILE_OK)
				{
					printf ("get_mimetype_from_filename: ERROR: mimetype address out of bounds!\n");

					sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
					if (sp == NULL)
					{
						// error
						printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
						return (NULL);
					}
					return (sp);		// exit
				}

				strcpy ((char *) &data[mimetype_addr], (const char *) mimetype[i].mimetype);
				found_mimetype = 1;
				break;
			}
		}
	}

	if (found_mimetype == 0)
	{
		// no mimetype found, use octet/stream

		if (strlen_safe ((const char *) mimetype_octet_stream, MAXLINELEN) > mimetype_len - 1)
		{
			printf ("get_mimetype_from_filename: ERROR mimetype string overflow!\n");

			sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
				return (NULL);
			}
			return (sp);
		}
		else
		{
			// N16: validate the destination before the copy
			if (data_addr_check (mimetype_addr, 24) != ERR_FILE_OK)
			{
				printf ("get_mimetype_from_filename: ERROR: mimetype address out of bounds!\n");

				sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
				if (sp == NULL)
				{
					// error
					printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
					return (NULL);
				}
				return (sp);
			}

			strcpy ((char *) &data[mimetype_addr], (const char *) mimetype_octet_stream);

			sp = stpushi (0, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
				return (NULL);
			}
		}
	}
	else
	{
        // return-start
		sp = stpushi (0, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("get_mimetype_from_filename: ERROR: stack corrupt!\n");
			return (NULL);
		}
        // return-end
	}

	// printf ("get_mimetype_from_filename: mimetype: '%s'\n", &data[mimetype_addr]);

	return (sp);
}

U1 *socket_send_file (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// send file requested by "GET" HTTP command
	// for building a simple webserver in brackets

	S8 nameaddr ALIGN;
	S8 mimetype_addr ALIGN;
	S8 handle;
	S8 name_len ALIGN;
	S8 mime_len ALIGN;

	FILE *file;
	U1 file_name[256];
	U1 file_size_str[256];
	S8 file_size ALIGN;

	S8 header_len ALIGN;
	S8 ret ALIGN;
    S8 write_size ALIGN;
    S8 todo_size ALIGN;

	sp = stpopi ((U1 *) &mimetype_addr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_send_file: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &nameaddr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_send_file: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &handle, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_send_file: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// N2: validate the handle before writing into sockets[handle].buf
	ret = socket_open_check (handle);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// N17: validate the program-supplied addresses before use
	if (data_addr_check (nameaddr, 0) != ERR_FILE_OK ||
	    data_addr_check (mimetype_addr, 0) != ERR_FILE_OK)
	{
		printf ("ERROR: socket_send_file: address out of bounds!\n");
		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// N9: strlen_safe() returns 0 for overlong input, so the old
	// "> 255" rejection never triggered; use a bounded scan instead
	name_len = strlen_bounded (&data[nameaddr], 255);
	if (name_len >= 255 || data_addr_check (nameaddr, name_len) != ERR_FILE_OK)
	{
		printf ("ERROR: socket_send_file: file name too long or out of bounds!\n");
		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	#if SANDBOX
	if (get_sandbox_filename (&data[nameaddr], file_name, 255) != 0)
	{
		printf ("ERROR: socket_send_file: illegal filename: %s\n", &data[nameaddr]);
		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}
	#else
	if (strlen_safe (&data[nameaddr], MAXLINELEN) < 255)
	{
		strcpy ((char *) file_name, (char *) &data[nameaddr]);
	}
	else
	{
		printf ("ERROR: socket_send_file: filename too long!\n");
		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}
	#endif

	file = fopen ((char *) file_name, "r");
	if (file == NULL)
	{
		// send 404 not found

		printf ("socket_send_file: 404 not found: '%s'\n", file_name);

		strcpy ((char *) sockets[handle].buf, "HTTP/1.1 404 Not Found");
		strcat ((char *) sockets[handle].buf, "\n");

		header_len = strlen_safe ((const char *) sockets[handle].buf, MAXLINELEN);
		ret = exe_swrite (handle, header_len);
		if (ret != ERR_FILE_OK)
		{
			printf ("socket_send_file: ERROR: sending data!\n");

			// push ERROR code ERROR
			sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("socket_send_file: ERROR: stack corrupt!\n");
				return (NULL);
			}
			return (sp);
		}

		// set 404.html as filename
		#if SANDBOX
		if (get_sandbox_filename ((U1 *) "web/404.html", file_name, 255) != 0)
		{
			printf ("ERROR: socket_send_file: illegal filename: web/404.html\n");
			// N21: push an error code instead of returning NULL
			sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("socket_send_file: ERROR: stack corrupt!\n");
				return (NULL);
			}
			return (sp);
		}
		#else
		strcpy ((char *) file_name, (char *) "web/404.html");
		#endif

		// printf ("socket_send_file: DEBUG: 404 filename: %s\n", file_name);

		file = fopen ((char *) file_name, "r");
		if (file == NULL)
		{
			// push ERROR code ERROR
			printf ("socket_send_file: ERROR: can't open file: 404.html !\n");

			sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("socket_send_file: ERROR: stack corrupt!\n");
				return (NULL);
			}
			return (sp);
		}

		printf ("socket_send_file: sending 404.html file\n");

		// N9: the old code staged a second "HTTP/1.1 200 OK" status line
		// into buf here - the 404 status sent above is the only status
		// line of the response, so this write is removed
	}
	else
	{
		// file found

		// send 200 OK, file found

		strcpy ((char *) sockets[handle].buf, "HTTP/1.1 200 OK");
		strcat ((char *) sockets[handle].buf, "\n");

		header_len = strlen_safe ((const char *) sockets[handle].buf, MAXLINELEN);
		ret = exe_swrite (handle, header_len);
		if (ret != ERR_FILE_OK)
		{
			printf ("socket_send_file: ERROR: sending data!\n");

			// push ERROR code ERROR
			sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("socket_send_file: ERROR: stack corrupt!\n");
				fclose (file);
				return (NULL);
			}
			fclose (file);
			return (sp);
		}
	}

	// get file size
	fseek (file, 0, SEEK_END);
	// N9: ftell() can fail; a negative file_size would turn the write
	// size into a huge size_t in the loop below
	file_size = ftell (file);
	if (file_size < 0)
	{
		printf ("socket_send_file: ERROR: can't get file size!\n");
		fclose (file);

		sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}
	// rewind
	fseek (file, 0, SEEK_SET);

	// send server name
	strcpy ((char *) sockets[handle].buf, "Server: L1VM webserver/1.0");
	strcat ((char *) sockets[handle].buf, "\n");

	header_len = strlen_safe ((const char *) sockets[handle].buf, MAXLINELEN);
	ret = exe_swrite (handle, header_len);
	if (ret != ERR_FILE_OK)
	{
		printf ("socket_send_file: ERROR: sending data!\n");

		// push ERROR code ERROR
		sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			fclose (file);
			return (NULL);
		}
		fclose (file);
		return (sp);
	}

	sprintf ((char *) file_size_str, "%lli", file_size);

	// send content length
	strcpy ((char *) sockets[handle].buf, "Content-Length: ");

	header_len = strlen_safe ((const char *) sockets[handle].buf, MAXLINELEN);
	ret = exe_swrite (handle, header_len);
	if (ret != ERR_FILE_OK)
	{
		printf ("socket_send_file: ERROR: sending data!\n");

		// push ERROR code ERROR
		sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			fclose (file);
			return (NULL);
		}
		fclose (file);
		return (sp);
	}

	strcpy ((char *) sockets[handle].buf, (const char *) file_size_str);
	strcat ((char *) sockets[handle].buf, "\n");

	header_len = strlen_safe ((const char *) sockets[handle].buf, MAXLINELEN);
	ret = exe_swrite (handle, header_len);
	if (ret != ERR_FILE_OK)
	{
		printf ("socket_send_file: ERROR: sending data!\n");

		// push ERROR code ERROR
		sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			fclose (file);
			return (NULL);
		}
		fclose (file);
		return (sp);
	}

	// send connection close
	strcpy ((char *) sockets[handle].buf, "Connection: close");
	strcat ((char *) sockets[handle].buf, "\n");

	header_len = strlen_safe ((const char *) sockets[handle].buf, MAXLINELEN);
	ret = exe_swrite (handle, header_len);
	if (ret != ERR_FILE_OK)
	{
		printf ("socket_send_file: ERROR: sending data!\n");

		// push ERROR code ERROR
		sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			fclose (file);
			return (NULL);
		}
		fclose (file);
		return (sp);
	}

	// send content type and mimetype
	// N17: the mimetype string comes from program memory - keep it bounded
	mime_len = strlen_bounded (&data[mimetype_addr], 255);
	if (mime_len >= 255 || data_addr_check (mimetype_addr, mime_len) != ERR_FILE_OK)
	{
		printf ("socket_send_file: ERROR: mimetype too long or out of bounds!\n");
		fclose (file);

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	strcpy ((char *) sockets[handle].buf, "Content-Type: ");
	strcat ((char *) sockets[handle].buf, (const char *) &data[mimetype_addr]);
	strcat ((char *) sockets[handle].buf, "\n\n");

	header_len = strlen_safe ((const char *) sockets[handle].buf, MAXLINELEN);
	ret = exe_swrite (handle, header_len);
	if (ret != ERR_FILE_OK)
	{
		printf ("socket_send_file: ERROR: sending data!\n");

		// push ERROR code ERROR
		sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_send_file: ERROR: stack corrupt!\n");
			fclose (file);
			return (NULL);
		}
		fclose (file);
		return (sp);
	}


	// send file
	if (file_size < SOCKBUFSIZE)
    {
        write_size = file_size;
    }
    else
    {
        write_size = SOCKBUFSIZE - 1;
    }

    todo_size = file_size;

	do
	{
		//ch = fgetc (file);
		//if (feof (file)) break;
		//
		// fread(buffer, sizeof(buffer), 1, filePointer);
		//printf ("write_size: %lli\n", write_size);

        ret = fread (sockets[handle].buf, sizeof (U1), write_size, file);
        // printf ("ret: %lli\n", ret);

        // N9: on a short read the buffer tail is stale data - the old code
        // pushed an error but kept sending; abort instead
        if ((S8) ret != write_size)
        {
            printf ("socket_send_file: ERROR: reading data!\n");

			fclose (file);

			// push ERROR code ERROR
			sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("socket_send_file: ERROR: stack corrupt!\n");
				return (NULL);
			}
			return (sp);
        }

		ret = exe_swrite (handle, write_size);
		if (ret != ERR_FILE_OK)
		{
			printf ("socket_send_file: ERROR: sending data!\n");

			// close the file before pushing: a failed push must not leak it
			fclose (file);

			// push ERROR code ERROR
			sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("socket_send_file: ERROR: stack corrupt!\n");
				return (NULL);
			}
			return (sp);
		}

        todo_size = todo_size - write_size;
        if (todo_size < SOCKBUFSIZE)
        {
            write_size = todo_size;
        }

        // I1: the usleep(10000) throttle per chunk was removed - it capped
        // local transfers to ~1 MB/s for no benefit

        //printf ("send file: todo_size: %lli, of: %lli\n", todo_size, file_size);

	} while (write_size > 0);

	fclose (file);

	// push ERROR code OK
	// return-start
	sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
	if (sp == NULL)
	{
		// error
		printf ("socket_send_file: ERROR: stack corrupt!\n");
		return (NULL);
	}
	return (sp);
    // return-end
}

U1 *socket_handle_get (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	S8 get_stringaddr ALIGN;
	S8 filenameaddr ALIGN;
	S8 filenamelen ALIGN;
	U1 ch;
	S8 i ALIGN;
	S8 j ALIGN = 0;
	S8 slen ALIGN;
	S8 filestrlen ALIGN;
	U1 found_dot = 0;

	sp = stpopi ((U1 *) &filenamelen, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_handle_get: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &filenameaddr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_handle_get: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &get_stringaddr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_handle_get: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// printf ("socket_handle_get: GET: '%s'\n", &data[get_stringaddr]);

	// N17/N6: validate the program-supplied addresses before use
	if (data_addr_check (get_stringaddr, 0) != ERR_FILE_OK ||
	    data_addr_check (filenameaddr, 0) != ERR_FILE_OK)
	{
		printf ("socket_handle_get: ERROR: address out of bounds!\n");

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_handle_get: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// N5: strlen_safe() returns 0 for overlong input; use a bounded scan
	slen = strlen_bounded ((const U1 *) &data[get_stringaddr], 255);
	if (slen == 0 || slen >= 255 || data_addr_check (get_stringaddr, slen) != ERR_FILE_OK)
	{
		// error empty or overlong string
		printf ("socket_handle_get: got empty or overlong input string!\n");

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_handle_get: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// printf ("socket_handle_get: slen: %lli\n", slen);

	if (slen > 3)
	{
		if (data[get_stringaddr] == 'G' && data[get_stringaddr + 1] == 'E' && data[get_stringaddr + 2] == 'T')
  		{
			// printf ("socket_handle_get: get filename from input...\n");

			j = 0;
	  		for (i = 4; i < slen; i++)
			{
				ch = data[get_stringaddr + i];

				if (ch != ' ')
				{
					// N6: bound the copy by the filename buffer length
					if (j >= filenamelen - 1)
					{
						printf ("socket_handle_get: ERROR: filename too long!\n");

						sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
						if (sp == NULL)
						{
							// error
							printf ("socket_handle_get: ERROR: stack corrupt!\n");
							return (NULL);
						}
						return (sp);
					}

					data[filenameaddr + j] = ch;
					j++;
				}
				else
				{
					data[filenameaddr + j] = '\0';	// end of string
					break;
				}
			}

			// N6: the loop can end without hitting a space - NUL-terminate
			data[filenameaddr + j] = '\0';
		}
	}

	if (j == 0)
	{
		// input was: GET / HTTP/1.1
		// set index.html as filename

		// printf ("filename len: %lli\n", filenamelen);

		if (filenamelen < 11)
		{
			// N6: error filename string to small! ("index.html" + NUL = 11 bytes)
			printf ("socket_handle_get: filename string to short!\n");

			sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("socket_handle_get: ERROR: stack corrupt!\n");
				return (NULL);
			}
			return (sp);
		}

		strcpy ((char *) &data[filenameaddr], "index.html");
	}
	// printf ("socket_handle_get: filename: '%s'\n", &data[filenameaddr]);

	filestrlen = strlen_safe ((const char *) &data[filenameaddr], MAXLINELEN);
	for (i = 0; i < filestrlen; i++)
	{
		// check if "." is in filename
		if (data[filenameaddr + i] == '.')
		{
			found_dot = 1;
			break;
		}
	}
	if (found_dot == 0)
	{
		// tackon .html file extension
		if (filestrlen + 5 < filenamelen)
		{
			strcat ((char *) &data[filenameaddr], ".html");
		}
	}

    // return-start
	sp = stpushi (0, sp, sp_bottom);
	if (sp == NULL)
	{
		// error
		printf ("socket_handle_get: ERROR: stack corrupt!\n");
		return (NULL);
	}
	return (sp);
    // return-end
}

// data client socket code for connection with l1vm-data server ===============
S2 socket_data_read_string (S8 handle, U1 *string, S8 string_len)
{
     /* read CRLF or LF terminated line */

    S8 ret ALIGN;
    U1 ch = '\0';
    U1 end = FALSE;
    U1 error = FALSE;
    S8 i ALIGN = 0;

    if (string == NULL || string_len <= 0)
    {
        return (ERR_FILE_NUMBER);
    }

    while (! end)
    {
        // N8: route through exe_sread(): it validates the handle, picks the
        // right fd (serv_conn for accepted server slots instead of .socket),
        // handles SSL and reports EOF instead of blocking forever
        ret = exe_sread (handle, sizeof (U1));
        if (ret != ERR_FILE_OK)
        {
            error = TRUE;

            break;
        }

        ch = sockets[handle].buf[0];

        // N8: bounded scan: content may fill indices 0 .. string_len - 1,
        // the NUL then lands at index <= string_len
        if (ch != '\n')
        {
            if (i < string_len)
            {
                string[i] = ch;
                i++;
            }
            else
            {
               error = TRUE; end = TRUE;
            }
        }
        else
        {
            string[i] = '\0';
            end = TRUE;
        }
    }

	// printf ("socket_data_read_string: s: '%s'\n", string);

    if (error == FALSE)
    {
        return (ERR_FILE_OK);
    }
    else
    {
        return (ERR_FILE_READ);
    }
}

S2 socket_data_write_string (S8 handle, U1 *string)
{
     /* write string + LF terminated line */

    S8 ret ALIGN;
    U1 end = FALSE;
    S8 i ALIGN = -1;

    // N2/N20: validate the handle before touching sockets[handle].buf
    ret = socket_open_check (handle);
    if (ret != ERR_FILE_OK)
    {
        return (ret);
    }

    if (string == NULL)
    {
        return (ERR_FILE_NUMBER);
    }

    while (! end)
    {
		i++;

        // N20: bound the copy by the socket buffer size
        if (i >= SOCKBUFSIZE - 1)
        {
            printf ("socket_data_write_string: ERROR: string too long for socket buffer!\n");
            return (ERR_FILE_NUMBER);
        }

        sockets[handle].buf[i] = string[i];
        if (sockets[handle].buf[i] == '\0')
        {
            sockets[handle].buf[i] = '\n';
            end = TRUE;
        }
    }

	ret = exe_swrite (handle, i + 1);
	return (ret);
}


// get file code ==============================================================
U1 *socket_get_file (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
	// get file requested by "GET" HTTP command

	S8 i ALIGN;
	S8 j ALIGN;
	S8 n ALIGN;
	S8 requestaddr ALIGN;
	S8 handle;

	FILE *file;
	U1 file_name[256];
	U1 path_name[256];
	U1 file_size_str[256];
	S8 file_size ALIGN;
	U1 read_buf[256];
	U1 content_length[] = "Content-Length: ";
	U1 http[] = " HTTP/1.1";

	S8 header_len ALIGN;
	S8 ret ALIGN;

	U1 loop = 1;
	U1 found_content_length = 0;	// N19: Content-Length header must be present

	// N19: the old code left these uninitialized and ran atoi()/fopen()
	// on stack garbage when the server sent no Content-Length or no '/'
	file_size_str[0] = '\0';
	file_name[0] = '\0';

	sp = stpopi ((U1 *) &requestaddr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_get_file: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &handle, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_get_file: ERROR: stack corrupt!\n");
		return (NULL);
	}

	// N2: validate the handle before writing into sockets[handle].buf
	ret = socket_open_check (handle);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_get_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// N17: validate the program-supplied request address before use
	if (data_addr_check (requestaddr, 0) != ERR_FILE_OK)
	{
		printf ("socket_get_file: ERROR: request address out of bounds!\n");
		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_get_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// N4: strlen_safe() returns 0 for overlong input, so the old
	// "> MAXLINELEN - 5" rejection never triggered; use a bounded scan
	ret = strlen_bounded (&data[requestaddr], MAXLINELEN - 5 + 1);
	if (ret >= MAXLINELEN - 5 || data_addr_check (requestaddr, ret) != ERR_FILE_OK)
	{
		// error string too long or out of bounds
		printf ("socket_get_file: ERROR request size overflow!\n");
		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_get_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// send GET request to server
	strcpy ((char *) sockets[handle].buf, "GET ");
	strcat ((char *) sockets[handle].buf, (const char *) &data[requestaddr]);
	// add http version
	strcat ((char *) sockets[handle].buf, (const char *) http);
	strcat ((char *) sockets[handle].buf, "\n");

	// printf ("DEBUG: socket_get_file: '%s'\n", sockets[handle].buf);

	header_len = strlen_safe ((const char *) sockets[handle].buf, MAXLINELEN);
	ret = exe_swrite (handle, header_len);
	if (ret != ERR_FILE_OK)
	{
		printf ("socket_get_file: ERROR: sending data!\n");

		// push ERROR code ERROR
		sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_get_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// get response, wait for "Content_Length:"
	while (loop == 1)
	{
		if (socket_data_read_string (handle, read_buf, 255) != 0)
		{
			printf ("socket_get_file: ERROR reading data!\n");

			// push ERROR code ERROR
			sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("socket_get_file: ERROR: stack corrupt!\n");
				return (NULL);
			}
			return (sp);
		}

		// printf ("DEBUG: socket_get_file: answ: '%s'\n", read_buf);

		if (strlen_safe ((const char *) read_buf, MAXLINELEN) > strlen_safe ((const char *) content_length, MAXLINELEN))
		{
			// check if content length was sent
			ret = 1;
			for (i = 0; i < strlen_safe ((const char *) content_length, MAXLINELEN); i++)
			{
				if (read_buf[i] != content_length[i])
				{
					ret = 0;
				}
			}
			if (ret == 1)
			{
				// found string, get file size
				found_content_length = 1;

				n = 0;
				// N4: bound the copy by the size of file_size_str[]
				for (j = i; j < strlen_safe ((const char *) read_buf, MAXLINELEN); j++)
				{
					if (n >= (S8) sizeof (file_size_str) - 1)
					{
						break;
					}

					file_size_str[n] = read_buf[j];
					n++;
				}

				file_size_str[n] = '\0';
				// printf ("DEBUG: socket_get_file: filesize: %s\n", file_size_str);
			}
		}
		if (strlen_safe ((const char *) read_buf, MAXLINELEN) == 0)
		{
			// got end of header
			loop = 0;
		}
	}

	// N19: require a Content-Length header and a valid size
	if (found_content_length == 0)
	{
		printf ("socket_get_file: ERROR: no Content-Length header!\n");

		sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_get_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// get number of file size string
	file_size = atoi ((const char *) file_size_str);

	if (file_size < 0 || file_size > 512 * 1024 * 1024)
	{
		// N19: reject invalid/negative sizes, they would spin the download
		// loop or overflow the size arithmetic
		printf ("socket_get_file: ERROR: invalid file size: %lli\n", file_size);

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_get_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// get file name of request
	// N4: the request must contain a '/', otherwise file_name stays empty
	// and fopen() would run on uninitialized memory
	for (i = strlen_safe ((const char *) &data[requestaddr], MAXLINELEN) - 1; i > 0; i--)
	{
		if (data[requestaddr + i] == '/')
		{
			n = 0;
			for (j = i + 1; j < strlen_safe ((const char *) &data[requestaddr], MAXLINELEN); j++)
			{
				// N4: bound the copy by the size of file_name[]
				if (n >= (S8) sizeof (file_name) - 1)
				{
					break;
				}

				file_name[n] = data[requestaddr + j];
				n++;
			}
			file_name[n] = '\0';
		}
	}

	if (file_name[0] == '\0')
	{
		printf ("socket_get_file: ERROR: no file name in request!\n");

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_get_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// open file
	#if SANDBOX
	if (get_sandbox_filename (file_name, path_name, 255) != 0)
	{
		printf ("ERROR: socket_get_file: illegal filename: %s\n", file_name);
		// N21: push an error code instead of returning NULL
		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_get_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}
	#else
	strcpy (path_name, file_name);
	#endif

	// printf ("DEBUG: socket_get_file: filename: '%s'\n", path_name);

	file = fopen ((char *) path_name, "w");
	if (file == NULL)
	{
		// push ERROR code ERROR
		printf ("socket_get_file: ERROR: can't open file: '%s' !\n", path_name);

		sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_get_file: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	// get file
	for (i = 0; i < file_size; i++)
	{
		if (exe_sread (handle, 1) != ERR_FILE_OK)
		{
			printf ("socket_get_file: ERROR reading file data!\n");

			fclose (file);

			// push ERROR code ERROR
			sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
			if (sp == NULL)
			{
				// error
				printf ("socket_get_file: ERROR: stack corrupt!\n");
				return (NULL);
			}
			return (sp);
		}
		else
		{
			if (fputc (sockets[handle].buf[0], file) == EOF)
			{
				fclose (file);

				// push ERROR code ERROR
				sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
				if (sp == NULL)
				{
					// error
					printf ("socket_get_file: ERROR: stack corrupt!\n");
					return (NULL);
				}
				return (sp);
			}
		}
	}
	fclose (file);

    // return-start
	sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
	if (sp == NULL)
	{
		// error
		printf ("socket_get_file: ERROR: stack corrupt!\n");
		return (NULL);
	}
	return (sp);
    // return-end
}


// data send/receive ==========================================================

U1 *socket_store_int64 (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
    S8 handle;
	S8 name_addr ALIGN;
	S8 value ALIGN;

	U1 comm[] = "STORE INT64";
	U1 buf[512];
	S8 buf_len ALIGN = 511;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_store_int64: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &value, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_store_int64: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &name_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_store_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_store_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

	// send command
	ret = socket_data_write_string (handle, comm);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element name
	// N17: validate the program-supplied name address before dereferencing
	ret = data_addr_check (name_addr, 0);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_data_name: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	ret = socket_data_write_string (handle, &data[name_addr]);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element value
	if (snprintf ((char *) &buf, buf_len, "%lli", value) <= 0)
	{
		// conversion failed
        sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
	}

	ret = socket_data_write_string (handle, (U1 *) &buf);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// get answer string
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "ERROR") == 0)
	{
		printf ("socket_store_int64: ERROR: storing data!\n");

		sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
		return (sp);
	}
	else
	{
        // return-start
		sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
	    if (sp == NULL)
	    {
	        // error
	        printf ("socket_store_int64: ERROR: stack corrupt!\n");
	        return (NULL);
	    }
	    return (sp);
        // return-end
	}
}

U1 *socket_store_double (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
    S8 handle;
	S8 name_addr ALIGN;
	F8 value ALIGN;

	U1 comm[] = "STORE DOUBLE";
	U1 buf[512];
	S8 buf_len ALIGN = 511;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_store_double: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

	sp = stpopd ((U1 *) &value, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_store_double: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &name_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_store_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_store_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

	// send command
	ret = socket_data_write_string (handle, comm);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element name
	// N17: validate the program-supplied name address before dereferencing
	ret = data_addr_check (name_addr, 0);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_data_name: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	ret = socket_data_write_string (handle, &data[name_addr]);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element value
	if (snprintf ((char *) &buf, buf_len, "%10.10f", value) <= 0)
	{
		// conversion failed
        sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
	}

	ret = socket_data_write_string (handle, (U1 *) &buf);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// get answer string
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "ERROR") == 0)
	{
		printf ("socket_store_double: ERROR: storing data!\n");

		sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
		return (sp);
	}
	else
	{
        // return-start
		sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
	    if (sp == NULL)
	    {
	        // error
	        printf ("socket_store_double: ERROR: stack corrupt!\n");
	        return (NULL);
	    }
	    return (sp);
        // return-end
	}
}

// string =====================================================================
U1 *socket_store_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
    S8 handle;
	S8 name_addr ALIGN;
	S8 value_addr ALIGN;

	U1 comm[] = "STORE STRING";
	U1 buf[512];
	S8 buf_len ALIGN = 511;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_store_string: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &value_addr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("socket_store_string: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &name_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_store_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_store_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

	// send command
	ret = socket_data_write_string (handle, comm);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element name
	// N17: validate the program-supplied name and value addresses before
	// dereferencing them
	ret = data_addr_check (name_addr, 0);
	if (ret == ERR_FILE_OK)
	{
		ret = data_addr_check (value_addr, 0);
	}
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_store_string: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	ret = socket_data_write_string (handle, &data[name_addr]);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element value
    ret = socket_data_write_string (handle, &data[value_addr]);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// get answer string
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "ERROR") == 0)
	{
		printf ("socket_store_string: ERROR: storing data!\n");

		sp = stpushi (ERR_FILE_WRITE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_store_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
		return (sp);
	}
	else
	{
        // return-start
		sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
	    if (sp == NULL)
	    {
	        // error
	        printf ("socket_store_string: ERROR: stack corrupt!\n");
	        return (NULL);
	    }
	    return (sp);
        // return-end
	}
}

// get ========================================================================
U1 *socket_get_int64 (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
	S8 value ALIGN;
    S8 handle;
	S8 name_addr ALIGN;

	U1 comm[] = "GET INT64";
	U1 buf[512];
	S8 buf_len ALIGN = 511;
	char *endp;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_get_int64: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &name_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

	// send command
	ret = socket_data_write_string (handle, comm);
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_get_int64: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element name
	// N17: validate the program-supplied name address before dereferencing
	ret = data_addr_check (name_addr, 0);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_data_name: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	ret = socket_data_write_string (handle, &data[name_addr]);
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_get_int64: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// get answer string
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_get_int64: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "ERROR") == 0)
	{
		// push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_get_int64: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
	}

	value = strtoll ((const char *) buf, &endp, 10);

	// DEBUG
	// printf ("socket_get_int64: string: '%s'\n", buf);
	// printf ("socket_get_int64: value: %lli\n", value);

    // return-start
    sp = stpushi (value, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

U1 *socket_get_double (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
	F8 value ALIGN;
    S8 handle;
	S8 name_addr ALIGN;

	U1 comm[] = "GET DOUBLE";
	U1 buf[512];
	S8 buf_len ALIGN = 511;
	char *endp;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_get_double: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &name_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

	// send command
	ret = socket_data_write_string (handle, comm);
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushd (0.0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_get_double: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element name
	// N17: validate the program-supplied name address before dereferencing
	ret = data_addr_check (name_addr, 0);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_data_name: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	ret = socket_data_write_string (handle, &data[name_addr]);
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushd (0.0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_get_double: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// get answer string
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushd (0.0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_get_double: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "ERROR") == 0)
	{
		// push ZERO to stack, as empty read
        sp = stpushd (0.0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_get_double: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
	}

	value = strtod ((const char *) buf, &endp);

	// DEBUG
	// printf ("socket_get_double: string: '%s'\n", buf);
	// printf ("socket_get_double: value: %lli\n", value);

    // return-start
    sp = stpushd (value, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_double: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

// string =====================================================================
U1 *socket_get_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
    S8 handle;
	S8 name_addr ALIGN;
    S8 return_str_addr ALIGN;

	U1 comm[] = "GET STRING";
	U1 buf[512];
	S8 buf_len ALIGN = 511;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_get_string: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &return_str_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &name_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

	// send command
	ret = socket_data_write_string (handle, comm);
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_get_string: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element name
	// N17: validate the program-supplied name address before dereferencing
	ret = data_addr_check (name_addr, 0);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_data_name: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	ret = socket_data_write_string (handle, &data[name_addr]);
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_get_string: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// get answer string
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "ERROR") == 0)
	{
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
	}

    // copy buffer to return string
    { 
        S2 buf_len;
        buf_len = strlen_safe ((const char *) buf, MAXLINELEN);

        #if BOUNDSCHECK
        // N16: strcpy writes buf_len + 1 bytes (including NUL), so check
        // buf_len bytes of offset, not buf_len - 1
        if (memory_bounds (return_str_addr, buf_len) != 0)
        {
            printf ("socket_get_string: string oveflow!\n");
            sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        	if (sp == NULL)
        	{
        		// error
        		printf ("socket_get_string: ERROR: stack corrupt!\n");
        		return (NULL);
        	}
            return (sp);
        }
        #endif

        strcpy ((char *) &data[return_str_addr], (const char *) buf);
    }

    // return-start
    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_string: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}


// remove =====================================================================

U1 *socket_remove_int64 (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
	S8 value ALIGN;
    S8 handle;
	S8 name_addr ALIGN;

	U1 comm[] = "REMOVE INT64";
	U1 buf[512];
	S8 buf_len ALIGN = 511;
	char *endp;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_remove_int64: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &name_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

	// send command
	ret = socket_data_write_string (handle, comm);
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_remove_int64: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element name
	// N17: validate the program-supplied name address before dereferencing
	ret = data_addr_check (name_addr, 0);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_data_name: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	ret = socket_data_write_string (handle, &data[name_addr]);
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_remove_int64: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// get answer string
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_remove_int64: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "ERROR") == 0)
	{
		// push ZERO to stack, as empty read
        sp = stpushi (0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_remove_int64: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_int64: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
	}

	value = strtoll ((const char *) buf, &endp, 10);

	// DEBUG
	// printf ("socket_remove_int64: string: '%s'\n", buf);
	// printf ("socket_remove_int64: value: %lli\n", value);

    // return-start
    sp = stpushi (value, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_int64: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

U1 *socket_remove_double (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
	F8 value ALIGN;
    S8 handle;
	S8 name_addr ALIGN;

	U1 comm[] = "REMOVE DOUBLE";
	U1 buf[512];
	S8 buf_len ALIGN = 511;
	char *endp;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_remove_double: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &name_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

	// send command
	ret = socket_data_write_string (handle, comm);
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushd (0.0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_remove_double: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element name
	// N17: validate the program-supplied name address before dereferencing
	ret = data_addr_check (name_addr, 0);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_data_name: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	ret = socket_data_write_string (handle, &data[name_addr]);
    if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushd (0.0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_remove_double: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// get answer string
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        // push ZERO to stack, as empty read
        sp = stpushd (0.0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_remove_double: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "ERROR") == 0)
	{
		// push ZERO to stack, as empty read
        sp = stpushd (0.0, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("socket_remove_double: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_double: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
	}

	value = strtod ((const char *) buf, &endp);

	// DEBUG
	// printf ("socket_remove_double: string: '%s'\n", buf);
	// printf ("socket_remove_double: value: %lli\n", value);

    // return-start
    sp = stpushd (value, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_double: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_double: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

// string =====================================================================
U1 *socket_remove_string (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
    S8 handle;
	S8 name_addr ALIGN;
    S8 return_str_addr ALIGN;

	U1 comm[] = "REMOVE STRING";
	U1 buf[512];
	S8 buf_len ALIGN = 511;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_remove_string: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &return_str_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &name_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_string: ERROR: stack corrupt!\n");
        return (NULL);
    }

	// send command
	ret = socket_data_write_string (handle, comm);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element name
	// N17: validate the program-supplied name address before dereferencing
	ret = data_addr_check (name_addr, 0);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_data_name: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	ret = socket_data_write_string (handle, &data[name_addr]);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// get answer string
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "ERROR") == 0)
	{
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_remove_string: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
	}

    // copy buffer to return string
    { 
        S2 buf_len;
        buf_len = strlen_safe ((const char *) buf, MAXLINELEN);

        #if BOUNDSCHECK
        // N16: strcpy writes buf_len + 1 bytes (including NUL), so check
        // buf_len bytes of offset, not buf_len - 1
        if (memory_bounds (return_str_addr, buf_len) != 0)
        {
            printf ("socket_remove_string: string oveflow!\n");
            sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        	if (sp == NULL)
        	{
        		// error
        		printf ("socket_remove_string: ERROR: stack corrupt!\n");
        		return (NULL);
        	}
            return (sp);
        }
        #endif

        strcpy ((char *) &data[return_str_addr], (const char *) buf);
    }

    // return-start
    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_remove_string: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}

// get data info ==============================================================
U1 *socket_get_info (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 ret ALIGN;
    S8 handle;
	S8 name_addr ALIGN;
    S8 return_var_addr ALIGN;
	S8 return_type_addr ALIGN;

	U1 comm[] = "GET INFO";
	U1 buf[512];
	S8 buf_len ALIGN = 511;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: socket_get_info: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &return_type_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_info: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &return_var_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_info: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &name_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_info: ERROR: stack corrupt!\n");
        return (NULL);
    }

	sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_info: ERROR: stack corrupt!\n");
        return (NULL);
    }

	// send command
	ret = socket_data_write_string (handle, comm);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_info: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// send data element name
	// N17: validate the program-supplied name address before dereferencing
	ret = data_addr_check (name_addr, 0);
	if (ret != ERR_FILE_OK)
	{
		sp = stpushi (ret, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("socket_data_name: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	ret = socket_data_write_string (handle, &data[name_addr]);
    if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_info: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	// get answer var name string
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_info: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "ERROR") == 0)
	{
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_info: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
	}

    // copy buffer to return string
    { 
        S2 buf_len;
        buf_len = strlen_safe ((const char *) buf, MAXLINELEN);

        #if BOUNDSCHECK
        // N16: strcpy writes buf_len + 1 bytes (including NUL), so check
        // buf_len bytes of offset, not buf_len - 1
        if (memory_bounds (return_var_addr, buf_len) != 0)
        {
            printf ("socket_get_info: string oveflow!\n");
            sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        	if (sp == NULL)
        	{
        		// error
        		printf ("socket_get_info: ERROR: stack corrupt!\n");
        		return (NULL);
        	}
            return (sp);
        }
        #endif

        strcpy ((char *) &data[return_var_addr], (const char *) buf);
    }

	// get type
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_info: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // copy buffer to return string
    { 
        S2 buf_len;
        buf_len = strlen_safe ((const char *) buf, MAXLINELEN);

        #if BOUNDSCHECK
        // N16: strcpy writes buf_len + 1 bytes (including NUL), so check
        // buf_len bytes of offset, not buf_len - 1
        if (memory_bounds (return_type_addr, buf_len) != 0)
        {
            printf ("socket_get_info: string oveflow!\n");
            sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        	if (sp == NULL)
        	{
        		// error
        		printf ("socket_get_info: ERROR: stack corrupt!\n");
        		return (NULL);
        	}
            return (sp);
        }
        #endif

        strcpy ((char *) &data[return_type_addr], (const char *) buf);
    }

	// get OK
	ret = socket_data_read_string (handle, buf, buf_len);
	if (ret != ERR_FILE_OK)
    {
        sp = stpushi (ret, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_info: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

	if (strcmp ((const char *) buf, "OK") != 0)
	{
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("socket_get_info: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
	}

    // return-start
    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("socket_get_info: ERROR: stack corrupt!\n");
        return (NULL);
    }
    return (sp);
    // return-end
}
