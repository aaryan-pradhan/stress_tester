require('dotenv').config();
const express = require('express');
const cors = require('cors');
const { Pool } = require('pg');
const { Queue } = require('bullmq'); 

const app = express();
const PORT = 4000;

app.use(cors());
app.use(express.json());
app.use(express.static('public')); 

const pool = new Pool({
    user: 'postgres',
    host: '127.0.0.1', 
    database: 'postgres', 
    password: process.env.DB_PASSWORD, 
    port: 5432,
});


const stressQueue = new Queue('StressTests', { 
    connection: { host: '127.0.0.1', port: 6379 } 
});

app.post('/stress-test', async (req, res) => {
    console.log("Incoming request received!");
    
    const { problem_statement, user_code } = req.body;
    
    if (!problem_statement || !user_code) {
        return res.status(400).json({ error: "Missing code or problem statement!" });
    }
try {
        console.log("🗄️ [API] 2. Attempting to connect to PostgreSQL...");
        const dbResult = await pool.query(
            `INSERT INTO stress_jobs (problem_statement, user_code, status) 
             VALUES ($1, $2, 'Pending') RETURNING id`,
            [problem_statement, user_code]
        );
        const ticketId = dbResult.rows[0].id;
        console.log(`Postgres Success! Ticket ID: ${ticketId}`);

      console.log(" Attempting to push to Redis Message Queue...");
        
        const safeJobId = "ticket_" + ticketId; 
        
        await stressQueue.add('evaluate', { 
            ticketId: ticketId, 
            problem_statement: problem_statement, 
            user_code: user_code 
        }, { 
            jobId: safeJobId,
            
            attempts: 5,               
            backoff: {
                type: 'exponential',   
                delay: 5000            
            }
        });
        
        console.log("Redis Success! Job pushed.");
        res.json({ message: "Code queued!", ticket_id: ticketId });
    } catch (err) {
        console.error("ERROR CAUGHT:", err.message);
        res.status(500).json({ error: "Failed to create ticket." });
    }

});
app.get('/status/:id', async (req, res) => {
    const ticketId = req.params.id;
    try {
        
        const dbResult = await pool.query(`SELECT status, result FROM stress_jobs WHERE id = $1`, [ticketId]);
        if (dbResult.rows.length === 0) return res.status(404).json({ error: "Ticket not found." });
        
        if (dbResult.rows[0].status === 'Completed') {
            return res.json({ status: 'Completed', result: dbResult.rows[0].result });
        }

        
        const job = await stressQueue.getJob("ticket_" + ticketId);
        if (job) {
            const mqState = await job.getState(); 
            const displayStatus = (mqState === 'active') ? 'Running' : 'Pending';
            return res.json({ status: displayStatus, result: null });
        }

       
        res.json({ status: 'Pending', result: null });
    } catch (err) {
        res.status(500).json({ error: "Failed to check status." });
    }
});

app.listen(PORT, () => console.log(`API + Message Queue running on Port ${PORT}`));