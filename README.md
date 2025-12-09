# COMP2017-Collaborative-Markdown-Document-Editor

This project implements a simulated collaborative Markdown document editing system in C, following the specification provided by the University of Sydney’s COMP2017/9017 Assignment 2. The system consists of a server–client architecture supporting concurrent edits, document versioning, synchronisation, formatting commands, and role-based authorisation.

The document is maintained in an efficient in-memory structure on the server, while each connected client keeps a synchronised local copy based on versioned broadcast updates.


## System Overview

### Server

The server hosts the authoritative Markdown document and manages all collaborative editing activities. It acts as the central coordinator ensuring that all updates are consistent and correctly ordered.

It accepts client connections through named pipes (FIFOs) and creates one POSIX thread per client. Each thread handles communication independently, enabling concurrent interactions with multiple users.

All editing commands are processed atomically and strictly according to their timestamps. This guarantees deterministic behaviour and prevents race conditions during collaborative edits.

Authentication is performed using the rules defined in roles.txt, where the server enforces both read-only and read-write permissions. Only authorized clients may issue modifying commands.

To keep all clients synchronized, the server periodically broadcasts document updates and version increments. This ensures that each client maintains an accurate and consistent view of the shared document.

During editing, the server applies cursor-adjustment rules to handle deletions, position shifts, and overlapping edits. These rules preserve the structural integrity of the Markdown file.

When all clients have disconnected, the server safely saves the final version of doc.md before shutting down.


### Client

The client begins by connecting to the server using the server’s PID, performing a handshake via SIGRTMIN and SIGRTMIN+1 to establish communication. This ensures that both sides verify each other's identity before exchanging data.

Once connected, the client sends editing commands such as INSERT, DEL, NEWLINE, HEADING, and BOLD. These commands modify the authoritative document hosted by the server.

At the same time, the client receives continuous version updates from the server. These updates allow it to maintain a synchronized local copy of the document that reflects the server’s authoritative state.

The client also supports several debugging and inspection commands. For example, DOC? retrieves the current document, PERM? reveals the user's permissions, and LOG? shows recent edits processed by the server.

Through this interaction model, the client preserves a coherent real-time collaborative editing experience while respecting permissions and version consistency.


## Supported Markdown Operations

The system supports a broad range of Markdown features required for collaborative editing. This includes headings (#, ##, ###), bold and italic text, inline code, blockquotes, and both ordered and unordered lists.

It also supports horizontal rules and hyperlinks, allowing the document to contain rich formatting beyond plain text.

Core editing primitives—NEWLINE, INSERT, and DEL—serve as the foundation for modifying document structure. Their behaviour must follow strict syntactic rules and whitespace handling defined by the assignment specification.

By combining these formatting and structural capabilities, the system enables users to collaboratively construct well-formatted Markdown documents while maintaining consistent behaviour across clients.