/*
 * This file ssl.c is part of L1vm.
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

// This code is based on a tutorial at https://aticleworld.com/ssl-server-client-using-openssl-in-c/
// It was modified to fit and I did add error checking to make it safer!

#include "../../../include/global.h"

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
void bzero (void *s, size_t n);

/* set alignment for Android ARM */
#undef ALIGN
#if DO_ALIGNMENT
#define ALIGN		__attribute__ ((aligned(8)))
// #pragma message ("ALIGNMENT FOR 64 bit ON")
#else
#define ALIGN
#endif

#define SOCKADDRESSLEN      46      /* max ip len: IPv6 text is up to 45 chars + NUL
                                       (must match the definition in net.c!) */
#define SOCKBUFSIZE         10240    /* socket data buffer len */
#define SOCKTIMEO_SEC       60      /* I1: socket I/O timeout in seconds */
#define SSL_DEBUG           0       /* L9: 1 = print certificate details */

#define SOCKETOPEN 1              // state flags
#define SOCKETCLOSED 0

#define SOCKSERVER          0
#define SOCKCLIENT          1

#if _WIN32
#define SHUT_RDWR 2
#define MSG_NOSIGNAL MSG_WAITALL
#endif

#define FAIL -1

struct socket
{
    int socket;                                /* socket handle (must match net.c!) */
    int serv_conn;                           /* server connection (must match net.c!) */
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

extern struct socket *sockets;
extern S8 socketmax;


U1 get_sandbox_filename (U1 *filename, U1 *sandbox_filename, S2 max_name_len);

size_t strlen_safe (const char * str, S8 maxlen);
S8 get_free_socket_handle (void);

/* shared helpers defined in net.c */
S8 strlen_bounded (const U1 *str, S8 maxlen);
S2 socket_range_check (S8 handle);
S2 socket_open_check (S8 handle);
S2 data_addr_check (S8 addr, S8 last_offset);
char *get_ip_str (const struct sockaddr *sa, char *s, size_t maxlen);

// stack
U1 *stpushb (U1 data, U1 *sp, U1 *sp_bottom);
U1 *stpopb (U1 *data, U1 *sp, U1 *sp_top);
U1 *stpushi (S8 data, U1 *sp, U1 *sp_bottom);
U1 *stpopi (U1 *data, U1 *sp, U1 *sp_top);
U1 *stpushd (F8 data, U1 *sp, U1 *sp_bottom);
U1 *stpopd (U1 *data, U1 *sp, U1 *sp_top);
U1 *stack_type (U1 *data, U1 *sp, U1 *sp_top);

// server functions ==========================================================00
// Create the SSL socket and intialize the socket address structure
int OpenListener(int port)
{
    int sd;
    struct sockaddr_in addr;

    /* L7: check socket() - the old code passed -1 to bind() */
    sd = socket(PF_INET, SOCK_STREAM, 0);
    if (sd < 0)
    {
        perror("OpenListener: can't create socket");
        return (-1);
    }

    /* L7: SO_REUSEADDR, like the plain net.c server */
    {
        int yes = 1;
        setsockopt (sd, SOL_SOCKET, SO_REUSEADDR, (const char *) &yes, sizeof (int));
    }

    /* I1: I/O timeouts; accepted sockets inherit these on Linux */
    {
        struct timeval tv;
        tv.tv_sec = SOCKTIMEO_SEC;
        tv.tv_usec = 0;

        setsockopt (sd, SOL_SOCKET, SO_RCVTIMEO, (const char *) &tv, sizeof (tv));
        setsockopt (sd, SOL_SOCKET, SO_SNDTIMEO, (const char *) &tv, sizeof (tv));
    }

    bzero(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(sd, (struct sockaddr*)&addr, sizeof(addr)) != 0 )
    {
        /* L7: release the fd on every error path */
        perror("OpenListener: can't bind port");
        close (sd);
        return (-1);
    }
    if ( listen(sd, 10) != 0 )
    {
        perror("OpenListener: can't configure listening port");
        close (sd);
        return (-1);
    }
    return sd;
}

SSL_CTX* InitServerCTX(void)
{
    SSL_METHOD *method;
    SSL_CTX *ctx;
    /* L9: OpenSSL_add_all_algorithms() and SSL_load_error_strings() are
       deprecated no-ops since OpenSSL 1.1.0 and were called on every
       open - removed */
    method = (SSL_METHOD *) TLS_server_method();  /* create new server-method instance */
    ctx = SSL_CTX_new(method);   /* create new context from method */
    if ( ctx == NULL )
    {
        ERR_print_errors_fp(stderr);
        return (NULL);
    }
    /* L9: enforce a minimum protocol version (no TLS 1.0/1.1) */
    SSL_CTX_set_min_proto_version (ctx, TLS1_2_VERSION);
    return ctx;
}

int LoadCertificates(SSL_CTX* ctx, char* CertFile, char* KeyFile)
{
    /* set the local certificate from CertFile */
    if ( SSL_CTX_use_certificate_file(ctx, CertFile, SSL_FILETYPE_PEM) <= 0 )
    {
        ERR_print_errors_fp(stderr);
        return (1);
    }
    /* set the private key from KeyFile (may be the same as CertFile) */
    if ( SSL_CTX_use_PrivateKey_file(ctx, KeyFile, SSL_FILETYPE_PEM) <= 0 )
    {
        ERR_print_errors_fp(stderr);
        return (1);
    }
    /* verify private key */
    if ( !SSL_CTX_check_private_key(ctx) )
    {
        fprintf(stderr, "Private key does not match the public certificate\n");
        return (1);
    }

    // all ok
    return (0);
}

void ShowCerts(SSL* ssl)
{
#if SSL_DEBUG
    X509 *cert;
    char *line;
    cert = SSL_get_peer_certificate(ssl); /* Get certificates (if available) */
    if ( cert != NULL )
    {
        printf("Server certificates:\n");
        line = X509_NAME_oneline(X509_get_subject_name(cert), 0, 0);
        printf("Subject: %s\n", line);
        free(line);
        line = X509_NAME_oneline(X509_get_issuer_name(cert), 0, 0);
        printf("Issuer: %s\n", line);
        free(line);
        X509_free(cert);
    }
    else
        printf("No certificates.\n");
#else
    /* L9: debug output removed from production builds (SSL_DEBUG == 0) */
    (void) ssl;
#endif
}

// client functions ============================================================
int OpenConnection(const char *hostname, int port)
{
    int sd;
    struct hostent *host;
    struct sockaddr_in addr;
    if ( (host = gethostbyname(hostname)) == NULL )
    {
        perror(hostname);
        return (-1);
    }

    /* L8: gethostbyname() can return an entry with a NULL address */
    if (host->h_addr_list == NULL || host->h_addr_list[0] == NULL)
    {
        printf ("OpenConnection: %s: no address found!\n", hostname);
        return (-1);
    }

    /* L8: check socket() before use */
    sd = socket(PF_INET, SOCK_STREAM, 0);
    if (sd < 0)
    {
        perror("OpenConnection: can't create socket");
        return (-1);
    }

    /* I1: I/O timeouts, so a stalled peer cannot hang the VM thread */
    {
        struct timeval tv;
        tv.tv_sec = SOCKTIMEO_SEC;
        tv.tv_usec = 0;

        setsockopt (sd, SOL_SOCKET, SO_RCVTIMEO, (const char *) &tv, sizeof (tv));
        setsockopt (sd, SOL_SOCKET, SO_SNDTIMEO, (const char *) &tv, sizeof (tv));
    }

    bzero(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    /* L8: memcpy instead of the *(long*)(h_addr) strict-aliasing cast */
    memcpy (&addr.sin_addr.s_addr, host->h_addr_list[0], sizeof (addr.sin_addr.s_addr));

    if ( connect(sd, (struct sockaddr*)&addr, sizeof(addr)) != 0 )
    {
        close(sd);
        perror(hostname);
        return (-1);
    }

    return sd;
}

SSL_CTX* InitCTX(void)
{
    SSL_METHOD *method;
    SSL_CTX *ctx;
    /* L9: deprecated per-open init calls removed (see InitServerCTX) */
    method = (SSL_METHOD *) TLS_client_method();  /* Create new client-method instance */
    ctx = SSL_CTX_new(method);   /* Create new context */
    if ( ctx == NULL )
    {
        ERR_print_errors_fp(stderr);
        return (NULL);
    }
    /* L9: enforce a minimum protocol version (no TLS 1.0/1.1) */
    SSL_CTX_set_min_proto_version (ctx, TLS1_2_VERSION);
    return ctx;
}

// server ======================================================================
U1 *open_server_socket_ssl (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle ALIGN;
    S8 certificate_addr ALIGN;
    S8 port ALIGN;

    int server;
    SSL_CTX *ctx;

    S8 file_name_len ALIGN;
    U1 certificate_name[256];

    S8 ret ALIGN = 0;

    handle = get_free_socket_handle ();
    if (handle == -1)
    {
        /* error socket list full */
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: open_server_socket_ssl: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &port, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
		return (NULL);
	}

	sp = stpopi ((U1 *) &certificate_addr, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
		return (NULL);
	}

    if (handle < 0 || handle >= socketmax)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        printf ("ERROR: open_server_socket_ssl: handle out of range!\n");
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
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
			printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        printf ("ERROR: open_server_socket_ssl: handle %lli already open!\n", handle);
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // get certificate full name
    // N17: validate the program-supplied address before reading it
    if (data_addr_check (certificate_addr, 0) != ERR_FILE_OK)
    {
        printf ("ERROR: open_server_socket_ssl: certificate address out of bounds!\n");

        sp = stpushi (-1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

	// L9: strlen_safe() returns 0 for overlong input, so the old
	// "> 255" rejection was dead code; use a bounded scan instead
	file_name_len = strlen_bounded ((const U1 *) &data[certificate_addr], 255);
	if (file_name_len >= 255 || data_addr_check (certificate_addr, file_name_len) != ERR_FILE_OK)
	{
		printf ("ERROR: open_server_socket_ssl: certificate file name too long or out of bounds!\n");

		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}

	#if SANDBOX
	if (get_sandbox_filename (&data[certificate_addr], certificate_name, 255) != 0)
	{
		printf ("ERROR: open_server_socket_ssl: illegal filename: %s\n", &data[certificate_addr]);

		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

		sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}
		return (sp);
	}
	#else
	strcpy ((char *) certificate_name, (char *) &data[certificate_addr]);
	#endif

    // L1: restructured - every error path returns immediately, frees the
    // context and never marks the slot as open; the context is created in
    // a local variable so a failed open cannot leak it
    ctx = InitServerCTX ();        /* initialize SSL */
    if (ctx == NULL)
    {
        ret = 1;
    }
    else
    {
        if (LoadCertificates (ctx, (char *) certificate_name, (char *) certificate_name) != 0)
        {
            ret = 1;
        }
    }

    server = -1;
    if (ret == 0)
    {
        server = OpenListener (port);    /* create server socket */
        if (server < 0)
        {
            // error
            ret = 1;
        }
    }

    if (ret != 0)
    {
        // error
        // L1: release the context; the slot stays closed and reusable
        if (ctx != NULL)
        {
            SSL_CTX_free (ctx);
        }

        sp = stpushi (-1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    // all ok!
    // N11: clear the (possibly reused) slot before filling it in
    memset (&sockets[handle], 0, sizeof (struct socket));

    // set the slot fields BEFORE pushing the return values
    sockets[handle].socket = server;
    sockets[handle].ctx = ctx;
    sockets[handle].type = SOCKSERVER;
    sockets[handle].state = SOCKETOPEN;
    sockets[handle].ssl_conn = 1;                     // SSL connection type
    strcpy ((char *) sockets[handle].client_ip, "");

    // return-start
    sp = stpushi (handle, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_server_socket_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }
    // return-end
    return (sp);
}

U1 *open_accept_server_ssl (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle ALIGN;
    int client;
    S8 new_handle ALIGN;

    struct sockaddr_in addr;
    socklen_t len = sizeof (addr);
    SSL *ssl;

    U1 ret = 0;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: open_accept_server_ssl: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
	if (sp == NULL)
	{
		// error
		printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
		return (NULL);
	}

    if (handle < 0 || handle >= socketmax)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

		printf ("ERROR:  open_accept_server_ssl: handle out of range!\n");
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // check if SSL server socket
    if (sockets[handle].ssl_conn != 1)
    {
        // error, no SSL socket
        sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        printf ("ERROR: open_accept_server_ssl: handle not a SSL server socket!\n");
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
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
			printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    new_handle = get_free_socket_handle ();
    if (new_handle == -1)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        /* error socket list full */
        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    client = accept (sockets[handle].socket, (struct sockaddr*) &addr, &len);  /* accept connection as usual */
    if (client == -1)
    {
        printf ("open_accept_server_ssl accept failed!\n");


		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (errno, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // printf("Connection: %s:%d\n",inet_ntoa(addr.sin_addr), ntohs(addr.sin_port));
    ssl = SSL_new (sockets[handle].ctx);              /* get new SSL state with context */
    if (ssl == NULL)
    {
        // L2: the old code called SSL_set_fd(NULL, client) -> crash
        ret = 1;
    }

    if ((ret == 0) && (SSL_set_fd (ssl, client) == 0))
    {
        ret = 1;
    }

    if (ret == 0)
    {
        S8 ret_accept ALIGN;
        ret_accept = SSL_accept (ssl);    /* do SSL-protocol accept */

        // L2: SSL_accept() fails with <= 0 (not only -1); the old code
        // only printed the error and marked the connection OPEN anyway
        if (ret_accept <= 0)
        {
            printf ("SSL_accept error!\n");
            ERR_print_errors_fp (stderr);
            ret = 1;
        }
        else
        {
            ShowCerts (ssl);        /* get any certificates */
        }
    }

    if (ret == 1)
    {
        // error happened before
        // L2: release the SSL state and the accepted fd - the old code
        // leaked both on every failed accept
        if (ssl != NULL)
        {
            SSL_free (ssl);
        }
        close (client);

        sp = stpushi (-1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }
        // exit on error!
        return (sp);
    }

    // L5/N11: fully initialize the (possibly reused) slot, the old code
    // left serv_conn / .socket / client_ip stale
    memset (&sockets[new_handle], 0, sizeof (struct socket));

    // L5: fill in the client ip like the plain accept path does
    if (get_ip_str ((struct sockaddr *) &addr, (char *) sockets[new_handle].client_ip, SOCKADDRESSLEN) == NULL)
    {
        // release the connection, it cannot be identified
        SSL_free (ssl);
        close (client);

        sp = stpushi (-1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_READ, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    // set the slot fields BEFORE pushing the return values
    sockets[new_handle].socket = client;
    sockets[new_handle].serv_conn = client;
    sockets[new_handle].servinfo = NULL;
    sockets[new_handle].state = SOCKETOPEN;
    sockets[new_handle].type = SOCKSERVER;
    sockets[new_handle].ssl = ssl;
    sockets[new_handle].ssl_conn = 1;

    // return-start
    sp = stpushi (new_handle, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_accept_server_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }
    // return-end

    return (sp);
}

U1 *close_accept_server_ssl (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle ALIGN;
    int sd;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: close_accept_server_ssl: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("close_accept_server_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }

    if (socket_range_check (handle) != ERR_FILE_OK)
    {
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_accept_server_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // check if SSL server socket
    if (sockets[handle].ssl_conn != 1)
    {
        // error, no SSL socket
        printf ("ERROR: close_accept_server_ssl: handle not a SSL server socket!\n");
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_accept_server_ssl: ERROR: stack corrupt!\n");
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
    		printf ("close_accept_server_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // L6: guard against a NULL ssl (the old L1 fall-through could leave a
    // slot OPEN with ssl == NULL -> SSL_get_fd(NULL) crash)
    if (sockets[handle].ssl != NULL)
    {
        sd = SSL_get_fd (sockets[handle].ssl);       /* get socket connection */
        SSL_free (sockets[handle].ssl);               /* release SSL state */
        sockets[handle].ssl = NULL;
    }
    else
    {
        sd = -1;
    }

    // L6: mark the slot CLOSED on every path, even when close() fails,
    // otherwise the slot stays OPEN with a freed SSL* and a closed fd
    sockets[handle].state = SOCKETCLOSED;
    strcpy ((char *) sockets[handle].client_ip, "");
    sockets[handle].servinfo = NULL;

    if ((sd >= 0) && (close (sd) == -1))
    {
        sp = stpushi (ERR_FILE_CLOSE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_accept_server_ssl: ERROR: stack corrupt!\n");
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
    		printf ("close_accept_server_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
        // return-end
    }
}

U1 *close_server_socket_ssl (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle ALIGN;
    int ret ALIGN;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: close_server_socket_ssl: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("close_server_socket_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }

    if (socket_range_check (handle) != ERR_FILE_OK)
    {
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_server_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // check if SSL server socket
    if (sockets[handle].ssl_conn != 1)
    {
        // error, no SSL socket
        printf ("ERROR: close_server_socket_ssl: handle not a SSL server socket!\n");
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_server_socket_ssl: ERROR: stack corrupt!\n");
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
    		printf ("close_server_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // L6: a shutdown() failure (e.g. ENOTCONN after the peer vanished)
    // must NOT abort - the old code left the slot OPEN with a live fd
    if (shutdown (sockets[handle].socket, SHUT_RDWR) == -1)   /* 0x02*/
    {
        printf ("close_server_socket_ssl: WARNING: shutdown failed!\n");
    }

    // mark the slot CLOSED on every path and release the resources
    // servinfo now points to a linked list of 1 or more struct addrinfos
    // ... do everything until you don't need servinfo anymore ....
    if (sockets[handle].servinfo != NULL)
    {
        freeaddrinfo (sockets[handle].servinfo); // free the linked-list
        sockets[handle].servinfo = NULL;
    }

    SSL_CTX_free (sockets[handle].ctx);            /* NULL-safe */
    sockets[handle].ctx = NULL;
    sockets[handle].state = SOCKETCLOSED;

    // L6: close() runs unconditionally; the slot is marked CLOSED even
    // when close() fails, so a retry cannot double-free or hit a reused fd
    ret = close (sockets[handle].socket);
    sockets[handle].socket = -1;

    if (ret == -1)
    {
        sp = stpushi (ERR_FILE_CLOSE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_server_socket_ssl: ERROR: stack corrupt!\n");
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
    		printf ("close_server_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
        // return-end
    }
}

// client ======================================================================
U1 *open_client_socket_ssl (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle ALIGN;
    S8 hostname_addr ALIGN;
    // N18: port is written by stpopi() as an S8 - an S2 here would
    // overflow the stack slot
    S8 port ALIGN;
    S8 hostname_len ALIGN;

    SSL_CTX *ctx;
    int server;
    SSL *ssl;

    handle = get_free_socket_handle ();
    if (handle == -1)
    {
        /* error socket list full */
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: open_client_socket_ssl: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &port, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &hostname_addr, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }

    // N17: validate the program-supplied hostname address before reading
    if (data_addr_check (hostname_addr, 0) != ERR_FILE_OK)
    {
        printf ("ERROR: open_client_socket_ssl: hostname address out of bounds!\n");

        sp = stpushi (-1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    hostname_len = strlen_bounded (&data[hostname_addr], MAXLINELEN);
    if (hostname_len >= MAXLINELEN - 1 || data_addr_check (hostname_addr, hostname_len) != ERR_FILE_OK)
    {
        printf ("ERROR: open_client_socket_ssl: hostname too long or out of bounds!\n");

        sp = stpushi (-1, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }

        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
        if (sp == NULL)
        {
            // error
            printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
            return (NULL);
        }
        return (sp);
    }

    if (socket_range_check (handle) != ERR_FILE_OK)
    {
		sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        printf ("ERROR: open_client_socket_ssl: handle out of range!\n");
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
			printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        printf ("ERROR: open_client_socket_ssl: handle %lli already open!\n", handle);
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    ctx = InitCTX ();
    if (ctx == NULL)
    {
        // error!
        sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    server = OpenConnection ((const char *) &data[hostname_addr], port);
    if (server < 0)
    {
        // error!
        // L4: release the context - the old code leaked it on this path
        SSL_CTX_free (ctx);

        sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // L4: check SSL_new() - the old code called SSL_set_fd(NULL, server)
    // and crashed inside OpenSSL
    ssl = SSL_new (ctx);      /* create new SSL connection state */
    if (ssl == NULL)
    {
        // error!
        ERR_print_errors_fp (stderr);
        close (server);
        SSL_CTX_free (ctx);

        sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    if (SSL_set_fd (ssl, server) == 0)    /* attach the socket descriptor */
    {
        // error!
        SSL_free (ssl);
        close (server);
        SSL_CTX_free (ctx);

        sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // L4: SSL_connect() fails with <= 0; errno is meaningless for SSL
    // errors - the details are in the OpenSSL error queue
    if ( SSL_connect (ssl) <= 0 )
    {
        // error!
        ERR_print_errors_fp (stderr);

        // L4: release fd, SSL state and context on the failed handshake
        SSL_free (ssl);
        close (server);
        SSL_CTX_free (ctx);

        sp = stpushi (-1, sp, sp_bottom);
		if (sp == NULL)
		{
			// error
			printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
			return (NULL);
		}

        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    ShowCerts (ssl);

    // N11: clear the (possibly reused) slot before filling it in
    memset (&sockets[handle], 0, sizeof (struct socket));

    // L3/L4: store everything (including the context!) and set the slot
    // fields BEFORE pushing the return values
    sockets[handle].socket = server;
    sockets[handle].ctx = ctx;
    sockets[handle].ssl = ssl;
    sockets[handle].type = SOCKCLIENT;
    sockets[handle].state = SOCKETOPEN;
    sockets[handle].ssl_conn = 1;                     // SSL connection type

    // return-start
    sp = stpushi (handle, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }

    sp = stpushi (ERR_FILE_OK, sp, sp_bottom);
    if (sp == NULL)
    {
        // error
        printf ("open_client_socket_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }
    // return-end
    return (sp);
}

U1 *close_client_socket_ssl (U1 *sp, U1 *sp_top, U1 *sp_bottom, U1 *data)
{
    S8 handle ALIGN;
    int ret ALIGN;

    if (sp == sp_top)
    {
        // nothing on stack!! can't pop!!

        printf ("FATAL ERROR: close_client_socket_ssl: stack pointer can't pop empty stack!\n");
        return (NULL);
    }

    sp = stpopi ((U1 *) &handle, sp, sp_top);
    if (sp == NULL)
    {
        // error
        printf ("close_client_socket_ssl: ERROR: stack corrupt!\n");
        return (NULL);
    }

    if (socket_range_check (handle) != ERR_FILE_OK)
    {
        sp = stpushi (ERR_FILE_NUMBER, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_client_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }

    // check if SSL client socket
    if (sockets[handle].ssl_conn != 1)
    {
        // error, no SSL socket
        // N26: the old message said "server" in the CLIENT close function
        printf ("ERROR: close_client_socket_ssl: handle not a SSL client socket!\n");
        sp = stpushi (ERR_FILE_OPEN, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_client_socket_ssl: ERROR: stack corrupt!\n");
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
    		printf ("close_client_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
    }


    // L6: guard against a NULL ssl pointer
    if (sockets[handle].ssl != NULL)
    {
        SSL_free (sockets[handle].ssl);        /* release connection state */
        sockets[handle].ssl = NULL;
    }

    // L3/L6: free exactly the context stored in this slot, mark the slot
    // CLOSED on every path (the old code freed a stale/NULL ctx and left
    // the slot OPEN when close() failed)
    SSL_CTX_free (sockets[handle].ctx);        /* release context (NULL-safe) */
    sockets[handle].ctx = NULL;
    sockets[handle].state = SOCKETCLOSED;

    ret = close (sockets[handle].socket);
    sockets[handle].socket = -1;

    if (ret == -1)
    {
        sp = stpushi (ERR_FILE_CLOSE, sp, sp_bottom);
    	if (sp == NULL)
    	{
    		// error
    		printf ("close_client_socket_ssl: ERROR: stack corrupt!\n");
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
    		printf ("close_client_socket_ssl: ERROR: stack corrupt!\n");
    		return (NULL);
    	}
        return (sp);
        // return-end
    }
}
