#include "SMTP.h"

namespace Upp {

namespace Ini {
	INI_BOOL(Smtp_Trace, false, "Activates HTTP requests tracing")
	INI_BOOL(Smtp_TraceBody, false, "Activates HTTP requests body tracing")
	INI_BOOL(Smtp_CompressLog, false, "Activates log compression (removes long hex/encode64-like data)")
};

#define LLOG(x)      do { if(Ini::Smtp_Trace) { if(Ini::Smtp_CompressLog) RLOG(CompressLog(String().Cat() << x)); else RLOG(x); } } while(0)
#define LLOGB(x)      do { if(Ini::Smtp_TraceBody) { if(Ini::Smtp_CompressLog) RLOG(CompressLog(String().Cat() << x)); else RLOG(x); } } while(0)

void Smtp::Trace(bool b)
{
    Ini::Smtp_Trace = b;
}

void Smtp::TraceBody(bool b)
{
    Ini::Smtp_TraceBody = b;
}

// Printable ASCII which no receiver decodes as an encoded word
static bool IsPlainHeader(const String& s)
{
	for(int i = 0; i < s.GetCount(); i++)
		if((byte)s[i] < ' ' || (byte)s[i] > 126)
			return false;
	return s.Find("=?") < 0;
}

// An end of line in an address would add a command or a header
static void CheckAddress(const String& s)
{
	for(int i = 0; i < s.GetCount(); i++)
		if((byte)s[i] < ' ' || (byte)s[i] == 127)
			throw Exc("Invalid character in an e-mail address.");
}

static String QuotedString(const String& s)
{
	String r = "\"";
	for(int i = 0; i < s.GetCount(); i++) {
		if(s[i] == '\"' || s[i] == '\\')
			r.Cat('\\');
		r.Cat(s[i]);
	}
	r.Cat('\"');
	return r;
}

// RFC 2231 form of a file name
static String PercentEncode(const String& s)
{
	String r;
	for(int i = 0; i < s.GetCount(); i++) {
		byte c = s[i];
		if(c < 128 && c && (IsAlNum(c) || strchr("!#$&+-.^_`|~", c)))
			r.Cat(c);
		else
			r << '%' << FormatIntHexUpper(c, 2);
	}
	return r;
}

// Folds the header at its spaces to lines of 78 characters
static void CatHeader(String& msg, const char *id, const String& value)
{
	const int maxlen = 78;
	String line = String(id) + ": " + value;
	auto CanFold = [&](int i) { // a line must not consist of spaces only
		return line[i] == ' ' && i + 1 < line.GetCount() && line[i + 1] != ' ';
	};
	int start = 0;
	while(line.GetCount() - start > maxlen) {
		int q = start + maxlen;
		while(q > start && !CanFold(q))
			q--;
		if(q == start) { // a longer word, fold after it
			q = start + maxlen + 1;
			while(q < line.GetCount() && !CanFold(q))
				q++;
			if(q >= line.GetCount())
				break;
		}
		msg << line.Mid(start, q - start) << "\r\n";
		start = q;
	}
	msg << line.Mid(start) << "\r\n";
}

// Lines end with CRLF, have at most 76 characters (with wrap) and never start with a dot
static void CatQuotedPrintable(String& msg, const String& text, bool wrap)
{
	int len = 0;
	for(const char *s = text.Begin(), *e = text.End(); s != e; s++) {
		if(*s == '\r' && s[1] == '\n')
			s++;
		if(*s == '\n') {
			msg.Cat("\r\n");
			len = 0;
			continue;
		}
		byte c = *s;
		bool last = s + 1 == e || s[1] == '\n' || s[1] == '\r' && s[2] == '\n';
		bool literal = c > ' ' && c < 127 && c != '=' || (c == ' ' || c == '\t') && !last;
		if(wrap && len + (literal ? 1 : 3) > 75) {
			msg.Cat("=\r\n");
			len = 0;
		}
		if(literal && !(c == '.' && len == 0)) {
			msg.Cat(c);
			len++;
		}
		else {
			msg << '=' << FormatIntHexUpper(c, 2);
			len += 3;
		}
	}
	if(len)
		msg.Cat("\r\n");
}

// RFC 5321, 4.5.2: all lines end with CRLF and a dot at the start of a line is doubled, so
// that the message cannot contain the line which ends it
static String DotStuff(const String& msg)
{
	String r;
	r.Reserve(msg.GetCount() + 100);
	for(const char *s = msg.Begin(), *e = msg.End(); s < e;) {
		const char *q = s;
		while(q < e && *q != '\r' && *q != '\n')
			q++;
		if(*s == '.')
			r.Cat('.');
		r.Cat(s, int(q - s));
		r.Cat("\r\n");
		s = q;
		if(s < e && *s == '\r') // CR without LF is an end of line too
			s++;
		if(s < e && *s == '\n')
			s++;
	}
	return r;
}

String Smtp::GetDomainName()
{
	String org;
	auto pos = sender.Find('@');
	if(pos >= 0) {
		auto start = ++pos, len = sender.GetLength();
		while(pos < len && sender[pos] != '>')
			pos++;
		org = sender.Mid(start, pos - start);
	}
	else org << TcpSocket::GetHostName();
	return org;
}

ValueMap Smtp::GetExtensions()
{
	ValueMap features;
	if(!smtp_msg.IsEmpty()) {
		StringStream ss(smtp_msg);
		ss.GetLine();
		while(!ss.IsEof()) {
			// Get smtp service extensions.
			auto e = NormalizeSpaces(TrimBoth(ss.GetLine().Mid(4)));
			Vector<String> v = Split(e, ' ');
			if(v.IsEmpty())
				continue;
			features.GetAdd(ToLower(v[0]));
			for(auto i = 1; i < v.GetCount(); i++)
				features(v[0]) << v[i];
		}
	}
	return pick(features);
}

int Smtp::GetSmtpCode(const String& s)
{
	if(s.IsVoid() || s.GetLength() < 3 || !IsDigit(s[0]) || !IsDigit(s[1]) || !IsDigit(s[2]))
		return -1;
	return StrInt(s.Mid(0, 3));
}

void Smtp::SetSender()
{
	// Specify the e-mail address of the sender.
	SendRecvOK("MAIL FROM:<" + sender + ">");
}

void Smtp::SetRecipients()
{
	// A single e-mail can be sent to multiple recipients.
	for(auto& rcp : to)
		SendRecv("RCPT TO:<" + rcp + ">");
}

void Smtp::SendRecv(const String& s)
{
	// We need to check the control connection.
	if(!IsOpen())
		throw Exc("Socket is not open.");

	// Send request.
	if(!s.IsEmpty())
		SendData(s + "\r\n");

	// Receive response.
	// Response can be "multiline".
	smtp_msg = GetLine();
	smtp_code = GetSmtpCode(smtp_msg);
	if(smtp_code == -1)
		throw Exc("Recv failed. " << GetErrorDesc());
	LLOG("<< " << smtp_msg);
	smtp_msg.Cat('\n');
	if(smtp_msg[3] && smtp_msg[3] == '-') {
		for(;;) {
			auto line = GetLine();
			if(line.IsVoid()) {
				throw Exc("Recv failed: " << GetErrorDesc());
			}
			auto end_code = GetSmtpCode(line);
			LLOG("<< " << line);
			smtp_msg.Cat(line);
			smtp_msg.Cat('\n');
			if(smtp_code == end_code && line[3] && line[3] == ' ')
				break;
		}
	}
}

void Smtp::SendRecvOK(const String& s)
{
	SendRecv(s);
	if(!ReplyIsSuccess())
		throw Exc(smtp_msg);
}

bool Smtp::SendHello()
{
	auto org = GetDomainName();
	// Try EHLO command first.
	// EHLO command may return available service extensions.
	SendRecv("EHLO " << org);
	if(!ReplyIsSuccess()) {
		// Fall back to original client greeting if EHLO fails.
		SendRecvOK("HELO " << org);
		return false;
	}
	return true;
}

void Smtp::StartTls()
{
	SendRecv("STARTTLS");
	if(!ReplyIsSuccess() || !StartSSL())
		throw Exc("Unable to init TLS session. " + GetErrorDesc());
	LLOG("++ STARTTLS successful.");
}

void Smtp::Authenticate()
{
	if(!IsNull(auth_user)) {
		SendRecv("AUTH LOGIN");
		while(ReplyIsPending()){
			auto param = ToLower(Base64Decode(smtp_msg.GetIter(4), smtp_msg.End()));
			if(param == "username:")
				SendRecv(Base64Encode(auth_user));
			else
			if(param == "password:")
				SendRecv(Base64Encode(auth_pwd));
			else
				throw Exc("Unknown prompt of the server in AUTH LOGIN.");
		}
		if(!ReplyIsSuccess())
			throw Exc(smtp_msg);
	}
}

void Smtp::Quit()
{
	SendRecv("QUIT");
}

void Smtp::SendMail(const String& msg_)
{
	SetSender();
	SetRecipients();

	// Now send the actual e-mail.
	SendRecv("DATA");
	if(ReplyIsPending()) {
		SendRecv((msg_.IsEmpty() ? GetMessage(true) : DotStuff(msg_)) + ".");
		if(ReplyIsSuccess())
			return;
	}
	throw Exc(smtp_msg);
}

void Smtp::SendData(const String &s)
{
	if(Ini::Smtp_TraceBody)
		LLOG(">> " << s);
	else
		LLOG(">> [Smtp send body: " << s.GetCharCount() << " bytes]");
	if(!PutAll(s))
		throw Exc("Send failed. " << GetErrorDesc());
}


//////////////////////////////////////////////////////////////////////
// Smtp::

static const char default_mime[] = "application/octet-stream";

String Smtp::Encode(const String& text)
{
	String txt = ToCharset(CHARSET_UTF8, text);
	if(IsPlainHeader(txt))
		return txt;
	// RFC 2047: a word has at most 75 characters and does not split a character of the text
	String r;
	for(int i = 0; i < txt.GetCount();) {
		int limit = min(i + 36, txt.GetCount());
		int end = limit;
		while(end < txt.GetCount() && end > i && (txt[end] & 0xC0) == 0x80)
			end--;
		if(end == i) // not UTF-8
			end = limit;
		if(i)
			r << ' ';
		r << "=?UTF-8?B?" << Base64Encode(txt.Mid(i, end - i)) << "?=";
		i = end;
	}
	return r;
}

Smtp& Smtp::To(const String& t, const String& name, AS a)
{
	to.Add(t);
	to_name.Add(name);
	as.Add(a);
	return *this;
}

Smtp& Smtp::Subject(const String& s)
{
	subject = s;
	return *this;
}

Smtp& Smtp::ReplyTo(const String& r, const String& name)
{
	reply_to = r;
	reply_to_name = name;
	return *this;
}

Smtp& Smtp::From(const String& f, const String& name, const String& s)
{
	from = f;
	from_name = name;
	sender = Nvl(s, f);
	return *this;
}

Smtp& Smtp::AttachFile(const char *filename, const char *mime)
{
	Attachment& attach = attachments.Add();
	attach.name = GetFileNamePos(filename);
	attach.mime = (mime ? mime : default_mime);
	attach.file = filename;
	return *this;
}

Smtp& Smtp::Attach(const char *name, const String& data, const char *mime)
{
	Attachment& attach = attachments.Add();
	attach.name = name;
	attach.mime = (mime ? mime : default_mime);
	attach.data = data;
	return *this;
}

String Smtp::FormatAddr(const String& addr, const String& name)
{
	String r;
	if(name.GetCount())
		r << (IsPlainHeader(name) ? QuotedString(name) : Encode(name)) << ' ';
	r << '<' << addr << '>';
	return r;
}

String Smtp::GetMessageID()
{
	int q = sender.Find('@');
	return message_id + (q >= 0 ? sender.Mid(q) : "@unknown_host.org");
}

bool Smtp::NoAdd(const char *id)
{
	return !(add_header.StartsWith(id + String(":")) || add_header.Find(String("\n") + id + ":") >= 0);
}

String Smtp::GetMessage(bool chunks)
{
	String delimiter = "=_" + AsString(Uuid::Create()); // "=_" is in no encoded text
	bool alter = body.GetCount() > 1;
	bool multi = !attachments.IsEmpty();

	String msg;
	if(!no_header) { // generate message header
		if(sender != from)
			CatHeader(msg, "Sender", sender);
		CatHeader(msg, "From", FormatAddr(from, from_name));
		static const AS as_list[] = { TO, CC }; // BCC is only in the envelope
		static const char *as_name[] = { "To", "CC" };
		for(int a = 0; a < __countof(as_list); a++) {
			String list;
			for(int i = 0; i < as.GetCount(); i++)
				if(as[i] == as_list[a])
					MergeWith(list, ", ", FormatAddr(to[i], to_name[i]));
			if(list.GetCount())
				CatHeader(msg, as_name[a], list);
		}
		if(!IsNull(subject) && NoAdd("Subject"))
			CatHeader(msg, "Subject", Encode(subject));
		if(!IsNull(reply_to) && NoAdd("Reply-To"))
			CatHeader(msg, "Reply-To", FormatAddr(reply_to, reply_to_name));
		if(NoAdd("Message-ID"))
			CatHeader(msg, "Message-ID", "<" + GetMessageID() + ">");
		if(!IsNull(time_sent) && NoAdd("Date")) {
			static const char *dayofweek[] =
			{ "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
			static const char *month[] =
			{ "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
			msg << "Date: "
				<< dayofweek[DayOfWeek(time_sent)] << ", "
				<< (int)time_sent.day << ' ' << month[time_sent.month - 1] << ' ' << (int)time_sent.year
				<< ' ' << Sprintf("%02d:%02d:%02d " + GetTimeZoneText(),
				                  time_sent.hour, time_sent.minute, time_sent.second)
				<< "\r\n";
		}
		if(NoAdd("MIME-Version"))
			msg << "MIME-Version: 1.0\r\n";
		msg << add_header;
		if(multi || alter) {
			if(NoAdd("Content-Type"))
				msg << "Content-Type: multipart/" << (alter ? "alternative" : "mixed")
					<< ";\r\n boundary=\"" << delimiter << "\"\r\n";
			msg << "\r\n";
		}
	}

	for(int i = 0; i < body.GetCount(); i++) {
		String m = mime[i];
		if(!no_header) {
			if(multi || alter)
				msg << "--" << delimiter << "\r\n";
			if(IsNull(m))
				m << "text/plain; charset=\"" << MIMECharsetName(CHARSET_DEFAULT) << "\"";
			msg << "Content-Type: " << m << "\r\n"
			"Content-Transfer-Encoding: quoted-printable\r\n";
		}
		if(!no_header_sep)
			msg << "\r\n";
		CatQuotedPrintable(msg, body[i], !no_header && !no_header_sep); // else the text can contain headers
	}
	for(int i = 0; i < attachments.GetCount(); i++) {
		const Attachment& a = attachments[i];
		One<Stream> source;
		if(a.file.GetCount()) {
			FileIn& in = source.Create<FileIn>();
			if(!in.Open(a.file))
				throw Exc("Unable to open attachment file " + a.file);
		}
		else
			source.Create<StringStream>().Open(a.data);
		String name = ToAscii(a.name);
		for(int j = 0; j < name.GetCount(); j++)
			if((byte)name[j] < ' ' || (byte)name[j] > 126)
				name.Set(j, '_');
		name = QuotedString(name);
		String disposition = "attachment; filename=" + name;
		if(!IsPlainHeader(a.name))
			disposition << "; filename*=UTF-8''" << PercentEncode(ToCharset(CHARSET_UTF8, a.name));
		msg << "--" << delimiter << "\r\n";
		CatHeader(msg, "Content-Type", a.mime + "; name=" + name);
		msg << "Content-Transfer-Encoding: base64\r\n";
		CatHeader(msg, "Content-Disposition", disposition);
		msg << "\r\n";

		char buffer[57]; // a line of 76 characters
		for(int c; (c = source -> Get(buffer, sizeof(buffer))) != 0;)
		{
			msg.Cat(Base64Encode(buffer, buffer + c));
			msg.Cat('\r');
			msg.Cat('\n');
			if(msg.GetLength() >= 65536 && chunks) {
				SendData(msg);
				msg = Null;
			}
		}
	}
	if(multi || alter)
		msg << "--" << delimiter << "--\r\n";
	LLOGB("Msg:");
	LLOGB(msg);

	return msg;
}

bool Smtp::Send(const String& msg_)
{
	smtp_code = 0;
	smtp_msg.Clear();

	try {
		if(IsNull(host))
			throw Exc(t_("Host not set."));

		if(to.IsEmpty())
			throw Exc(t_("Recipient not set."));

		CheckAddress(from);
		CheckAddress(sender);
		CheckAddress(reply_to);
		for(const String& rcp : to)
			CheckAddress(rcp);

		SSLServerNameIndication(host); // the certificate of the server has to be issued for this name
		if(!Connect(host, Nvl(port, starttls ? 587 : (ssl ? 465 : 25))))
			throw Exc(Format("Cannot open socket %s:%d: %s", host, port, GetErrorDesc()));

		GlobalTimeout(request_timeout);

		if(ssl)
			if(!StartSSL())
				throw Exc("Unable to start SSL. " + GetErrorDesc());

		// Receive initial message.
		SendRecv(Null);

		// Send HELO/EHLO command and query smtp service extensions.
		bool ehlo = SendHello();
		if(starttls) { // must never continue without the encryption
			if(!ehlo || GetExtensions().Find("starttls") < 0)
				throw Exc("STARTTLS is not supported by the server.");
			StartTls();
			SendHello();
		}

		// Everything is fine. Let us login now.
		Authenticate();

		// Send mail.
		SendMail(msg_);

		// Close connection. The server has accepted the message, so a failure does not matter:
		// reporting it would make the caller send the message again.
		try {
			Quit();
		}
		catch(Exc e) {
			LLOG("-- QUIT: " << e);
		}
		return true;
	}
	catch(Exc e) {
		error = e;
		LLOG("-- " << error);
		return false;
	}
}

Smtp& Smtp::New() {
	to.Clear();
	to_name.Clear();
	as.Clear();
	body.Clear();
	mime.Clear();
	attachments.Clear();
	subject.Clear();
	error.Clear();
	add_header.Clear();
	from.Clear();
	from_name.Clear();
	sender.Clear();
	reply_to.Clear();
	reply_to_name.Clear();
	message_id = AsString(Uuid::Create());
	return *this;
}

Smtp::Smtp()
{
	port = Null;
	no_header = no_header_sep = false;
	time_sent = GetSysTime();
	request_timeout = 120000;
	smtp_code = 0;
	ssl = false;
	starttls = false;
	New();
}

}
