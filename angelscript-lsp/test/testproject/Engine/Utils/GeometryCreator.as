namespace GeometryCreator
{
    shared ScriptedMesh@ createSphereMesh(float radius, int polyCountX, int polyCountY)
    {
        float PI = 3.14159;
        float RECIPROCAL_PI64 = 1 / PI;

        array<Vertex3D>@ vertices = array<Vertex3D>();
        array<uint16>@ indices = array<uint16>();


        if (polyCountX < 2)
            polyCountX = 2;
        if (polyCountY < 2)
            polyCountY = 2;

        if (polyCountX * polyCountY > 32767) // prevent u16 overflow
        {
            if (polyCountX > polyCountY) // prevent u16 overflow
                polyCountX = 32767 / polyCountY - 1;
            else
                polyCountY = 32767 / (polyCountX + 1);
        }

        const uint polyCountXPitch = polyCountX + 1; // get to same vertex on next level

        vertices.resize(polyCountXPitch * polyCountY + 2);
	    indices.resize(polyCountX * polyCountY * 6);

        SColor clr = SColor(255, 255, 255, 255);

        uint i=0;
	    uint level = 0;

        for (int p1 = 0; p1 < polyCountY-1; ++p1)
        {
            for (int p2 = 0; p2 < polyCountX - 1; ++p2)
            {
                const uint curr = level + p2;
                indices[i] = curr + polyCountXPitch;
                indices[++i] = curr;
                indices[++i] = curr + 1;
                indices[++i] = curr + polyCountXPitch;
                indices[++i] = curr+1;
                indices[++i] = curr + 1 + polyCountXPitch;
                ++i;
            }

            // the connectors from front to end
            indices[i] = level + polyCountX - 1 + polyCountXPitch;
            indices[++i] = level + polyCountX - 1;
            indices[++i] = level + polyCountX;
            ++i;

            indices[i] = level + polyCountX - 1 + polyCountXPitch;
            indices[++i] = level + polyCountX;
            indices[++i] = level + polyCountX + polyCountXPitch;
            ++i;
            level += polyCountXPitch;
        }

        const uint polyCountSq = polyCountXPitch * polyCountY; // top point
        const uint polyCountSq1 = polyCountSq + 1; // bottom point
        const uint polyCountSqM1 = (polyCountY - 1) * polyCountXPitch; // last row's first vertex

        for (int p2 = 0; p2 < polyCountX - 1; ++p2)
        {
            // create triangles which are at the top of the sphere
            indices[i] = polyCountSq;
            indices[++i] = p2 + 1;
            indices[++i] = p2;
            ++i;

            // create triangles which are at the bottom of the sphere
            indices[i] = polyCountSqM1 + p2;
            indices[++i] = polyCountSqM1 + p2 + 1;
            indices[++i] = polyCountSq1;
            ++i;
        }

        // create final triangle which is at the top of the sphere
        indices[i] = polyCountSq;
        indices[++i] = polyCountX;
        indices[++i] = polyCountX-1;
        ++i;

        // create final triangle which is at the bottom of the sphere
        indices[i] = polyCountSqM1 + polyCountX - 1;
        indices[++i] = polyCountSqM1;
        indices[++i] = polyCountSq1;

        // calculate the angle which separates all points in a circle
        const double AngleX = 2 * PI / polyCountX;
        const double AngleY = PI / polyCountY;

        i = 0;

        // we don't start at 0.
        double ay = 0;//AngleY / 2;

        for (int y = 0; y < polyCountY; ++y)
        {
		    ay += AngleY;
            const double sinay = sin(ay);
            double axz = 0;

            // calculate the necessary vertices without the doubled one
		    for (int xz = 0; xz < polyCountX; ++xz)
            {
                vector3df pos(radius * cos(axz) * sinay, radius * cos(ay), radius * sin(axz) * sinay);

                // for spheres the normal is the position
                vector3df normal = pos;
                normal.normalize();

                // calculate texture coordinates via sphere mapping
                // tu is the same on each level, so only calculate once
                float tu = 0.5f;

                if (y==0)
                {
                    if (normal.Y != -1.0f && normal.Y != 1.0f)
                        tu = acos(clamp(normal.X/sinay, -1.0, 1.0)) * 0.5 * RECIPROCAL_PI64;
                    if (normal.Z < 0.0f)
                        tu=1-tu;
                }
                else
                    tu = vertices[i-polyCountXPitch].TCoord.X;
            

                vertices[i] = Vertex3D(pos, normal, clr, vector2df(tu, ay * RECIPROCAL_PI64));
			    ++i;
			    axz += AngleX;
            }

            // This is the doubled vertex on the initial position
            vertices[i] = vertices[i-polyCountX];
            vertices[i].TCoord.X=1.0f;
            ++i;
        }

        // the vertex at the top of the sphere
	    vertices[i] = Vertex3D(vector3df(0.0f,radius,0.0f), vector3df(0.0f,1.0f,0.0f), clr, vector2df(0.5f, 0.0f));

        // the vertex at the bottom of the sphere
	    ++i;
	    vertices[i] = Vertex3D(vector3df(0.0f,-radius,0.0f), vector3df(0.0f,-1.0f,0.0f), clr, vector2df(0.5f, 1.0f));
        MeshBuilder builder(vertices, indices, Material());

        ScriptedMesh@ mesh = builder.getScriptedMesh();
        mesh.recalculateBoundingBox();
        return mesh;

    }

    shared ScriptedMesh@ createBoxMesh(float size = 1.0f)
    {
        // Implement the creation of a box mesh here using the given size

        array<Vertex3D>@ vertices = array<Vertex3D>();
        array<uint16>@ indices = array<uint16>();

        /*
        indices = { 0,1,2, 0,2,3,       // Top
                    4,5,6, 4,6,7,       // Bottom
                    8,9,10, 8,10,11,    // Left
                    12,13,14, 12,14,15, // Right
                    16,17,18, 16,18,19, // Back
                    20,21,22, 20,22,23  // Front
                };
        */

        indices = { 2,1,0, 3,2,0,       // Top
                6,5,4, 7,6,4,       // Bottom
                10,9,8, 11,10,8,    // Left
                14,13,12, 15,14,12, // Right
                18,17,16, 19,18,16, // Back
                22,21,20, 23,22,20  // Front
            };


        vertices = 
        {
            // Top
            Vertex3D(vector3df(-0.5f, +0.5f, -0.5f) * size, vector3df(0, 1, 0), SColorf(), vector2df(0, 0)),
            Vertex3D(vector3df(+0.5f, +0.5f, -0.5f) * size, vector3df(0, 1, 0), SColorf(), vector2df(1, 0)),
            Vertex3D(vector3df(+0.5f, +0.5f, +0.5f) * size, vector3df(0, 1, 0), SColorf(), vector2df(1, 1)),
            Vertex3D(vector3df(-0.5f, +0.5f, +0.5f) * size, vector3df(0, 1, 0), SColorf(), vector2df(0, 1)),
            // Bottom                                                             
            Vertex3D(vector3df(-0.5f,-0.5f, +0.5f) * size, vector3df(0, -1, 0), SColorf(), vector2df(0, 0)),
            Vertex3D(vector3df(+0.5f,-0.5f, +0.5f) * size, vector3df(0, -1, 0), SColorf(), vector2df(1, 0)),
            Vertex3D(vector3df(+0.5f,-0.5f, -0.5f) * size, vector3df(0, -1, 0), SColorf(), vector2df(1, 1)),
            Vertex3D(vector3df(-0.5f,-0.5f, -0.5f) * size, vector3df(0, -1, 0), SColorf(), vector2df(0, 1)),
            // Left                                                               
            Vertex3D(vector3df(-0.5f, +0.5f, -0.5f) * size, vector3df(-1, 0, 0), SColorf(), vector2df(0, 0)),
            Vertex3D(vector3df(-0.5f, +0.5f, +0.5f) * size, vector3df(-1, 0, 0), SColorf(), vector2df(1, 0)),
            Vertex3D(vector3df(-0.5f, -0.5f, +0.5f) * size, vector3df(-1, 0, 0), SColorf(), vector2df(1, 1)),
            Vertex3D(vector3df(-0.5f, -0.5f, -0.5f) * size, vector3df(-1, 0, 0), SColorf(), vector2df(0, 1)),
            // Right                                                              
            Vertex3D(vector3df(+0.5f, +0.5f, +0.5f) * size, vector3df(1, 0, 0), SColorf(), vector2df(0, 0)),
            Vertex3D(vector3df(+0.5f, +0.5f, -0.5f) * size, vector3df(1, 0, 0), SColorf(), vector2df(1, 0)),
            Vertex3D(vector3df(+0.5f, -0.5f, -0.5f) * size, vector3df(1, 0, 0), SColorf(), vector2df(1, 1)),
            Vertex3D(vector3df(+0.5f, -0.5f, +0.5f) * size, vector3df(1, 0, 0), SColorf(), vector2df(0, 1)),
            // Back                                                               
            Vertex3D(vector3df(+0.5f, +0.5f, -0.5f) * size, vector3df(0, 0, -1), SColorf(), vector2df(0, 0)),
            Vertex3D(vector3df(-0.5f, +0.5f, -0.5f) * size, vector3df(0, 0, -1), SColorf(), vector2df(1, 0)),
            Vertex3D(vector3df(-0.5f, -0.5f, -0.5f) * size, vector3df(0, 0, -1), SColorf(), vector2df(1, 1)),
            Vertex3D(vector3df(+0.5f, -0.5f, -0.5f) * size, vector3df(0, 0, -1), SColorf(), vector2df(0, 1)),
            // Front                                                              
            Vertex3D(vector3df(-0.5f, +0.5f, +0.5f) * size, vector3df(0, 0, 1), SColorf(), vector2df(0, 0)),
            Vertex3D(vector3df(+0.5f, +0.5f, +0.5f) * size, vector3df(0, 0, 1), SColorf(), vector2df(1, 0)),
            Vertex3D(vector3df(+0.5f, -0.5f, +0.5f) * size, vector3df(0, 0, 1), SColorf(), vector2df(1, 1)),
            Vertex3D(vector3df(-0.5f, -0.5f, +0.5f) * size, vector3df(0, 0, 1), SColorf(), vector2df(0, 1)),
        };


        ScriptedMesh@ mesh = ScriptedMesh();

        mesh.setVertices(vertices);
        mesh.setIndices(indices);
        mesh.recalculateBoundingBox();
        return mesh; 
    }

    /* A cylinder with proper normals and texture coords */
    shared ScriptedMesh@ createCylinderMesh(const float radius, const float length, const uint tesselation, const SColor&in color = SColor(0xffffffff), const bool closeTop = true, const float oblique = 0.0f, const bool closeBottom = true)
    {
        const float PI = 3.1415;
        array<Vertex3D>@ vertices = array<Vertex3D>();
        array<uint16>@ indices = array<uint16>();

        const float recTesselation = 1.0f / float(tesselation);
        const float recTesselationHalf = recTesselation * 0.5f;
        const float angleStep = PI * 2.f * recTesselation;
        const float angleStepHalf = angleStep*0.5f;

        uint i = 0;
        Vertex3D vertex = Vertex3D();
        vertex.Color = color;

        vertices.reserve(tesselation * 4 + (closeTop ? 2 : 1));
        indices.reserve(tesselation * 2 * (closeTop ? 12 : 9));

        float tcx = 0.f;

        for ( i = 0; i != tesselation; ++i )
        {
            const float angle = angleStep * i;

            vertex.Position.X = radius * cos(angle);
            vertex.Position.Y = 0.f;
            vertex.Position.Z = radius * sin(angle);
            vertex.Normal = vertex.Position;
            vertex.Normal.normalize();
            vertex.TCoord.X = tcx;
            vertex.TCoord.Y = 0.f;
            vertices.insertLast(vertex);

            vertex.Position.X += oblique;
            vertex.Position.Y = length;
            vertex.Normal = vertex.Position;
            vertex.Normal.normalize();
            vertex.TCoord.Y = 1.f;
            vertices.insertLast(vertex);

            vertex.Position.X = radius * cos(angle + angleStepHalf);
            vertex.Position.Y = 0.f;
            vertex.Position.Z = radius * sin(angle + angleStepHalf);
            vertex.Normal = vertex.Position;
            vertex.Normal.normalize();
            vertex.TCoord.X = tcx + recTesselationHalf;
            vertex.TCoord.Y = 0.f;
            vertices.insertLast(vertex);

            vertex.Position.X += oblique;
            vertex.Position.Y = length;
            vertex.Normal = vertex.Position;
            vertex.Normal.normalize();
            vertex.TCoord.Y = 1.f;
            vertices.insertLast(vertex);
            tcx += recTesselation;
        }

        const uint nonWrappedSize = tesselation* 4 - 2;
        for ( i = 0; i != nonWrappedSize; i += 2 )
        {
            indices.insertLast( i + 2 );
            indices.insertLast( i + 0 );
            indices.insertLast( i + 1 );

            indices.insertLast( i + 2 );
            indices.insertLast( i + 1 );
            indices.insertLast( i + 3 );
        }

        indices.insertLast( 0 );
        indices.insertLast( i + 0 );
        indices.insertLast( i + 1 );

        indices.insertLast( 0 );
        indices.insertLast( i + 1 );
        indices.insertLast( 1 );

        // close down
        vertex.Position.X = 0.f;
        vertex.Position.Y = 0.f;
        vertex.Position.Z = 0.f;
        vertex.Normal.X = 0.f;
        vertex.Normal.Y = -1.f;
        vertex.Normal.Z = 0.f;
        vertex.TCoord.X = 1.f;
        vertex.TCoord.Y = 1.f;
        uint index = vertices.length() - 1;

        if (closeBottom)
        {
            vertices.insertLast(vertex);

            index = vertices.length() - 1;

            for ( i = 0; i != nonWrappedSize; i += 2 )
            {
                indices.insertLast( index );
                indices.insertLast( i + 0 );
                indices.insertLast( i + 2 );
            }

            indices.insertLast( index );
            indices.insertLast( i + 0 );
            indices.insertLast( 0 );
        }

        if (closeTop)
        {
            // close top
            vertex.Position.X = oblique;
            vertex.Position.Y = length;
            vertex.Position.Z = 0.f;
            vertex.Normal.X = 0.f;
            vertex.Normal.Y = 1.f;
            vertex.Normal.Z = 0.f;
            vertex.TCoord.X = 0.f;
            vertex.TCoord.Y = 0.f;
            vertices.insertLast(vertex);

            index = vertices.length() - 1;

            for ( i = 0; i != nonWrappedSize; i += 2 )
            {
                indices.insertLast( i + 1 );
                indices.insertLast( index );
                indices.insertLast( i + 3 );
            }

            indices.insertLast( i + 1 );
            indices.insertLast( index );
            indices.insertLast( 1 );
        }

        ScriptedMesh mesh;
        mesh.setVertices(vertices);
        mesh.setIndices(indices);
        mesh.recalculateBoundingBox();
        return mesh;
    }
}