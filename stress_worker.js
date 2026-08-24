require('dotenv').config();
const { Pool } = require('pg');
const { GoogleGenerativeAI } = require("@google/generative-ai");
const fs = require('fs').promises;
const path = require('path');
const { Worker } = require('bullmq'); 
const { runStressTest } = require('./fuzzer');
const { spawn, execSync } = require('child_process');

const pool = new Pool({
    user: 'postgres', host: '127.0.0.1', database: 'postgres', password: process.env.DB_PASSWORD, port: 5432,
});

const genAI = new GoogleGenerativeAI(process.env.GEMINI_API_KEY);
const model = genAI.getGenerativeModel({ model: "gemini-1.5-pro", generationConfig: { temperature: 0.2 } });
// const model = genAI.getGenerativeModel({ model: "gemini-2.5-flash", generationConfig: { temperature: 0.2 } });

try {
    console.log("Compiling C TCP Server...");
    execSync('gcc fuzzer.c -o fuzzer.out');
    
    console.log("Launching C TCP Server in the background...");
    const cServer = spawn('./fuzzer.out');

    cServer.stdout.on('data', (data) => console.log(`[C-SERVER] ${data.toString().trim()}`));
    cServer.stderr.on('data', (data) => console.error(`[C-SERVER ERR] ${data.toString().trim()}`));

    process.on('SIGINT', () => {
        console.log("\nShutting down C Server...");
        cServer.kill();
        process.exit();
    });
} catch (err) {
    console.error("Failed to compile or start the C Server:", err.message);
    process.exit(1);
}

console.log("Multi-Threaded Worker is standing by...");

const worker = new Worker('StressTests', async (job) => {
    const { ticketId, problem_statement, user_code } = job.data;
    const workDir = path.resolve(__dirname, `temp_ticket_${ticketId}`);

    console.log(`[Job ${ticketId}] AI is generating test constraints...`);

    try {
        const prompt = `
            You are a strict C++ systems engineer building an automated testing pipeline.
            
            Problem Statement: 
            ${problem_statement}
            
            Task:
            1. Generate a simple, clean, standard C++ Brute Force solution for the problem.
            2. Generate a ruthless C++ Test Case Generator.

            CRITICAL CONSTRAINTS FOR THE GENERATOR:
            - Step 1: Scan the Problem Statement above for explicit mathematical boundaries.
            - Step 2 (IF FOUND): You MUST strictly obey the user's provided limits.
            - Step 3 (IF NOT FOUND): You MUST autonomously assume standard competitive programming limits (e.g., N up to 100,000, and array values ranging from -10^9 to 10^9).
            - Step 4 (EDGE CASES): Regardless of where the constraints came from, you MUST frequently generate the absolute minimum and maximum values allowed to trigger integer overflows. Inject all-negative arrays, all-zero arrays, and other edge cases.
            
            CRITICAL CONSTRAINTS FOR THE C++ CODE:
            - Write pure, standard C++ only.
            - ABSOLUTELY NO MACROS. Do not use #define for anything.
            - Use standard headers (<iostream>, <vector>, <random>, etc.).
            - DO NOT provide any text explanations or analysis. Output ONLY the code blocks.

            Format exactly like this:
            [[BRUTE]]
            // cpp code here
            [[GEN]]
            // cpp code here
        `;
        
        const aiResult = await model.generateContent(prompt);
        let codeOutput = aiResult.response.text().replace(/```cpp/gi, "").replace(/```/g, "");
        
        let bruteCode = codeOutput.split('[[BRUTE]]')[1]?.split('[[GEN]]')[0]?.trim();
        let genCode = codeOutput.split('[[GEN]]')[1]?.trim();

        if (!bruteCode || !genCode) throw new Error("AI failed to format the C++ code correctly.");

        const sanitizeCode = (code) => {
            return code.split('\n')
                .filter(line => !line.match(/^\s*#define\s+(int|size|max|min)\b/i))
                .join('\n');
        };

        bruteCode = sanitizeCode(bruteCode);
        genCode = sanitizeCode(genCode);
 
        console.log(`[Job ${ticketId}] Sandbox ready. Handing over to C Pipeline...`);
        
        await fs.mkdir(workDir, { recursive: true });
        
        const finalVerdict = await runStressTest(user_code, bruteCode, genCode, workDir);

        await fs.rm(workDir, { recursive: true, force: true });
        await pool.query(
            `UPDATE stress_jobs SET status = 'Completed', result = $1 WHERE id = $2`,
            [finalVerdict, ticketId]
        );

        console.log(`[Job ${ticketId}] Verdict saved successfully!`);
        
    } catch (err) {
        await fs.rm(workDir, { recursive: true, force: true }).catch(() => {});
        console.error(`Worker Error on Ticket #${ticketId}:`, err.message);
        
        await pool.query(
            `UPDATE stress_jobs SET status = 'Completed', result = $1 WHERE id = $2`,
            [`ERROR: ${err.message}`, ticketId]
        ).catch(()=> {}); 
    }
}, { 
    connection: { host: '127.0.0.1', port: 6379 },
    concurrency: 5 
});

worker.on('failed', (job, err) => {
    console.log(`Job ${job.id} failed: ${err.message}`);
});