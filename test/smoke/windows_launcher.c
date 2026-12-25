// Runs the DuckDB CLI with an extension loaded. If this process is killed, the CLI ends with it.
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

int main(void) {
	static wchar_t command[32768];
	const wchar_t *arguments = GetCommandLineW();
	const wchar_t *end = arguments[0] == L'"' ? wcschr(arguments + 1, L'"') : wcspbrk(arguments, L" \t");
	_snwprintf(command, 32767, L"\"%ls\" -unsigned -cmd \"%ls\"%ls", HOST, LOAD, end ? end + (*end == L'"') : L"");

	HANDLE job = CreateJobObjectW(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
	limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

	STARTUPINFOW startup = {sizeof(startup)};
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
	startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
	PROCESS_INFORMATION process;
	if (!CreateProcessW(NULL, command, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &startup, &process)) {
		fprintf(stderr, "cannot start DuckDB: error %lu\n", GetLastError());
		return 1;
	}
	AssignProcessToJobObject(job, process.hProcess);
	ResumeThread(process.hThread);
	WaitForSingleObject(process.hProcess, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(process.hProcess, &code);
	return (int)code;
}
